/* SPDX-License-Identifier: MIT */
/*
 * apple_bt_pcie.c - Windows 11 ARM64 KMDF PCIe Bluetooth HCI Transport Shell
 *                   for Apple Silicon Broadcom BCM4387 / BCM4388 / BCM4378.
 */

#include "apple_bt_pcie.h"
#include "../core/brcm_fw_loader.h"

/* ==========================================================================
 * Global WinPE Diagnostic Control Device State (\\.\AppleBtDiag)
 * ========================================================================== */

static WDFWAITLOCK              g_BtDiagLock = WDF_NO_HANDLE;
static WDFDEVICE                g_BtDiagDevice = WDF_NO_HANDLE;
static PAPPLE_BT_DEVICE_CONTEXT g_ActiveBtDevCtx = NULL;

static NTSTATUS BtStatusToNtStatus(brcm_status_t st);

_Success_(NT_SUCCESS(return))
static NTSTATUS BtAllocAlignedCommonBuf(
    _In_ WDFDMAENABLER DmaEnabler,
    _In_ SIZE_T RequestedBytes,
    _Out_ WDFCOMMONBUFFER *OutCommonBuf,
    _Outptr_ PUCHAR *OutVa,
    _Out_ UINT64 *OutIova);

static VOID BtDiagSleepMs(_In_ ULONG Milliseconds)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER delay;
        delay.QuadPart = -10000LL * (LONGLONG)Milliseconds;
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    } else {
        KeStallExecutionProcessor((Milliseconds > 50U ? 50U : Milliseconds) * 1000U);
    }
}

static VOID BtSnoopHciEventLocked(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ const brcm_hci_event_t *Evt)
{
    if (Evt->event_code == BRCM_HCI_EVT_CMD_COMPLETE && Evt->status == 0U) {
        if (Evt->cmd_opcode == BRCM_HCI_OP_RESET) {
            DevCtx->HciResetOk = TRUE;
        } else if (Evt->cmd_opcode == BRCM_HCI_OP_SET_EVENT_MASK) {
            DevCtx->EventMaskSet = TRUE;
        } else if (Evt->cmd_opcode == BRCM_HCI_OP_READ_LOCAL_VER && Evt->param_len >= 12U) {
            DevCtx->HciVersion    = Evt->params[4];
            DevCtx->LmpSubversion = brcm_get_le16(&Evt->params[10]);
            DevCtx->HasLocalVer   = TRUE;
        } else if (Evt->cmd_opcode == BRCM_HCI_OP_READ_BD_ADDR && Evt->param_len >= 10U) {
            RtlCopyMemory(DevCtx->BdAddr, &Evt->params[4], 6U);
            DevCtx->HasBdAddr = TRUE;
        }
    }

    if (DevCtx->FwStaged &&
        (DevCtx->BtIpc.state == BRCM_BT_STATE_READY ||
         DevCtx->BtIpc.state == BRCM_BT_STATE_RINGS_READY)) {
        DevCtx->PatchRamLoaded = TRUE;
    }
}

static VOID BtDiagPumpPatchRam(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx, _In_ ULONG TimeoutMs)
{
    ULONGLONG deadlineTicks = KeQueryInterruptTime() + ((ULONGLONG)TimeoutMs * 10000ULL);
    while (KeQueryInterruptTime() < deadlineTicks) {
        if (InterlockedCompareExchange(&DevCtx->DiagStopping, 0, 0) != 0 ||
            !DevCtx->TransportReady || DevCtx->DeviceQuiesced) {
            break;
        }

        BOOLEAN done = FALSE;
        BOOLEAN ringEmpty = FALSE;
        WdfSpinLockAcquire(DevCtx->IpcLock);
        for (ULONG batch = 0; batch < 32U; batch++) {
            if (DevCtx->BtIpc.state != BRCM_BT_STATE_MINIDRV_SENT &&
                DevCtx->BtIpc.state != BRCM_BT_STATE_PATCHRAM_XFER &&
                DevCtx->BtIpc.state != BRCM_BT_STATE_LAUNCH_SENT) {
                if (DevCtx->FwStaged && DevCtx->BtIpc.state == BRCM_BT_STATE_READY) {
                    DevCtx->PatchRamLoaded = TRUE;
                }
                done = TRUE;
                break;
            }
            brcm_hci_event_t evt;
            brcm_status_t est = brcm_bt_process_event(&DevCtx->BtIpc, &evt);
            if (est == BRCM_OK) {
                BtSnoopHciEventLocked(DevCtx, &evt);
            } else if (est == BRCM_ERR_RING_EMPTY) {
                ringEmpty = TRUE;
                break;
            } else {
                done = TRUE;
                break;
            }
        }
        WdfSpinLockRelease(DevCtx->IpcLock);

        if (done) {
            break;
        }
        if (ringEmpty) {
            BtDiagSleepMs(5U);
        }
    }
}

static NTSTATUS BtDiagSendAndWaitCmd(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ uint16_t Opcode,
    _In_ ULONG TimeoutMs)
{
    brcm_status_t sendSt = BRCM_ERR_NOT_READY;

    WdfSpinLockAcquire(DevCtx->IpcLock);
    if (DevCtx->TransportReady && DevCtx->BtIpc.initialized && !DevCtx->DeviceQuiesced) {
        sendSt = brcm_bt_send_hci_cmd(&DevCtx->BtIpc, Opcode, NULL, 0U);
    }
    WdfSpinLockRelease(DevCtx->IpcLock);

    if (sendSt != BRCM_OK) {
        return BtStatusToNtStatus(sendSt);
    }

    ULONGLONG deadlineTicks = KeQueryInterruptTime() + ((ULONGLONG)TimeoutMs * 10000ULL);
    while (KeQueryInterruptTime() < deadlineTicks) {
        if (InterlockedCompareExchange(&DevCtx->DiagStopping, 0, 0) != 0 ||
            !DevCtx->TransportReady || DevCtx->DeviceQuiesced) {
            return STATUS_CANCELLED;
        }

        BOOLEAN matched = FALSE;
        NTSTATUS cmdStatus = STATUS_SUCCESS;
        BOOLEAN ringEmpty = FALSE;

        WdfSpinLockAcquire(DevCtx->IpcLock);
        for (ULONG batch = 0; batch < 16U; batch++) {
            brcm_hci_event_t evt;
            brcm_status_t est = brcm_bt_process_event(&DevCtx->BtIpc, &evt);
            if (est == BRCM_OK) {
                BtSnoopHciEventLocked(DevCtx, &evt);
                if (evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE && evt.cmd_opcode == Opcode) {
                    matched   = TRUE;
                    cmdStatus = (evt.status == 0U) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
                    break;
                }
            } else if (est == BRCM_ERR_RING_EMPTY) {
                ringEmpty = TRUE;
                break;
            } else {
                matched   = TRUE;
                cmdStatus = BtStatusToNtStatus(est);
                break;
            }
        }
        WdfSpinLockRelease(DevCtx->IpcLock);

        if (matched) {
            return cmdStatus;
        }
        if (ringEmpty) {
            BtDiagSleepMs(5U);
        }
    }

    return STATUS_IO_TIMEOUT;
}

_Use_decl_annotations_
NTSTATUS AppleBtDiagEnsureControlDevice(WDFDRIVER Driver)
{
    if (g_BtDiagLock == WDF_NO_HANDLE) {
        return STATUS_DEVICE_NOT_READY;
    }

    (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
    if (g_BtDiagDevice != WDF_NO_HANDLE) {
        WdfWaitLockRelease(g_BtDiagLock);
        return STATUS_SUCCESS;
    }

    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    DECLARE_CONST_UNICODE_STRING(ntName, APPLE_BT_DIAG_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, APPLE_BT_DIAG_DOS_DEVICE_NAME);

    PWDFDEVICE_INIT ctrlInit = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (ctrlInit == NULL) {
        WdfWaitLockRelease(g_BtDiagLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(ctrlInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(ctrlInit, WdfDeviceIoBuffered);
    WdfDeviceInitSetCharacteristics(ctrlInit, FILE_DEVICE_SECURE_OPEN, FALSE);

    NTSTATUS status = WdfDeviceInitAssignName(ctrlInit, &ntName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(ctrlInit);
        WdfWaitLockRelease(g_BtDiagLock);
        return status;
    }

    WDFDEVICE ctrlDevice = WDF_NO_HANDLE;
    status = WdfDeviceCreate(&ctrlInit, WDF_NO_OBJECT_ATTRIBUTES, &ctrlDevice);
    if (!NT_SUCCESS(status)) {
        if (ctrlInit != NULL) {
            WdfDeviceInitFree(ctrlInit);
        }
        WdfWaitLockRelease(g_BtDiagLock);
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(ctrlDevice, &dosName);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDevice);
        WdfWaitLockRelease(g_BtDiagLock);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = AppleBtDiagEvtIoDeviceControl;

    status = WdfIoQueueCreate(ctrlDevice, &qCfg, &qAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDevice);
        WdfWaitLockRelease(g_BtDiagLock);
        return status;
    }

    WdfControlFinishInitializing(ctrlDevice);
    g_BtDiagDevice = ctrlDevice;
    WdfWaitLockRelease(g_BtDiagLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleBtDiagInit(WDFDRIVER Driver)
{
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = Driver;

    NTSTATUS status = WdfWaitLockCreate(&lockAttrs, &g_BtDiagLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = AppleBtDiagEnsureControlDevice(Driver);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt(BT): Failed to create %ws control device (status=0x%08X)\n",
                   APPLE_BT_DIAG_DOS_DEVICE_NAME, status);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleBtDiagDeleteControlDevice(VOID)
{
    WDFDEVICE ctrlDev = WDF_NO_HANDLE;

    if (g_BtDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        g_ActiveBtDevCtx = NULL;
        ctrlDev = g_BtDiagDevice;
        g_BtDiagDevice = WDF_NO_HANDLE;
        WdfWaitLockRelease(g_BtDiagLock);
    }

    if (ctrlDev != WDF_NO_HANDLE) {
        WdfObjectDelete(ctrlDev);
    }
}

_Use_decl_annotations_
VOID AppleBtDiagDriverUnload(VOID)
{
    AppleBtDiagDeleteControlDevice();
    g_ActiveBtDevCtx = NULL;
    g_BtDiagDevice   = WDF_NO_HANDLE;
    g_BtDiagLock     = WDF_NO_HANDLE;
}

_Use_decl_annotations_
VOID AppleBtDiagEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    if (g_BtDiagLock == WDF_NO_HANDLE) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    if (IoControlCode == IOCTL_APPLE_BT_DIAG_STATUS) {
        PAPPLE_BT_DIAG_STATUS_OUT out = NULL;
        NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(*out),
                                                         (PVOID *)&out,
                                                         NULL);
        if (!NT_SUCCESS(status) || out == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }

        RtlZeroMemory(out, sizeof(*out));
        out->version = APPLE_BT_DIAG_VERSION;

        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        PAPPLE_BT_DEVICE_CONTEXT devCtx = g_ActiveBtDevCtx;
        if (devCtx == NULL) {
            out->last_error = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        } else {
            NTSTATUS diagErr = devCtx->LastError;
            ULONG pendingEvtReads = 0U;
            ULONG pendingAclReads = 0U;
            if (devCtx->PendingEventReadQueue != WDF_NO_HANDLE) {
                (void)WdfIoQueueGetState(devCtx->PendingEventReadQueue, &pendingEvtReads, NULL);
            }
            if (devCtx->PendingAclReadQueue != WDF_NO_HANDLE) {
                (void)WdfIoQueueGetState(devCtx->PendingAclReadQueue, &pendingAclReads, NULL);
            }
            ULONG pendingReads = pendingEvtReads + pendingAclReads;

            if (!devCtx->FwStaged) {
                /* Firmware blobs not staged: keep LastError and never touch unbooted IPC */
                diagErr = devCtx->LastError;
            } else if (devCtx->FwIsRti && (!devCtx->PatchRamLoaded || !devCtx->RingsReady)) {
                /* Apple RTI firmware staged but RTI/Converged IPC ring setup not ready */
                diagErr = NT_SUCCESS(devCtx->LastError) ? STATUS_DEVICE_NOT_READY : devCtx->LastError;
            } else if (!devCtx->TransportReady || !devCtx->BtIpc.initialized || devCtx->DeviceQuiesced) {
                diagErr = STATUS_DEVICE_NOT_READY;
            } else if (pendingReads == 0U) {
                /* Firmware booted & no BTHPORT reader active: safe to pump & query HCI */
                if (!devCtx->FwIsRti) {
                    BtDiagPumpPatchRam(devCtx, APPLE_BT_DIAG_CMD_TIMEOUT_MS);
                }

                if (!devCtx->HciResetOk || (devCtx->PatchRamLoaded && !devCtx->PostPatchResetDone)) {
                    NTSTATUS rstSt = BtDiagSendAndWaitCmd(devCtx,
                                                          BRCM_HCI_OP_RESET,
                                                          APPLE_BT_DIAG_CMD_TIMEOUT_MS);
                    if (NT_SUCCESS(rstSt)) {
                        devCtx->HciResetOk = TRUE;
                        if (devCtx->PatchRamLoaded) {
                            devCtx->PostPatchResetDone = TRUE;
                        }
                        diagErr = STATUS_SUCCESS;
                    } else {
                        diagErr = rstSt;
                    }
                }

                if (devCtx->HciResetOk) {
                    if (!devCtx->EventMaskSet) {
                        WdfSpinLockAcquire(devCtx->IpcLock);
                        brcm_status_t emSt = brcm_bt_send_set_event_mask(&devCtx->BtIpc, NULL);
                        WdfSpinLockRelease(devCtx->IpcLock);
                        if (emSt == BRCM_OK) {
                            ULONGLONG emDeadline = KeQueryInterruptTime() +
                                                   ((ULONGLONG)APPLE_BT_DIAG_CMD_TIMEOUT_MS * 10000ULL);
                            while (KeQueryInterruptTime() < emDeadline && !devCtx->EventMaskSet) {
                                brcm_hci_event_t emEvt;
                                brcm_status_t est;
                                WdfSpinLockAcquire(devCtx->IpcLock);
                                est = brcm_bt_process_event(&devCtx->BtIpc, &emEvt);
                                if (est == BRCM_OK) {
                                    BtSnoopHciEventLocked(devCtx, &emEvt);
                                }
                                WdfSpinLockRelease(devCtx->IpcLock);
                                if (est == BRCM_ERR_RING_EMPTY) {
                                    BtDiagSleepMs(5U);
                                } else if (est != BRCM_OK) {
                                    break;
                                }
                            }
                        }
                    }
                    if (!devCtx->HasLocalVer) {
                        NTSTATUS verSt = BtDiagSendAndWaitCmd(devCtx,
                                                              BRCM_HCI_OP_READ_LOCAL_VER,
                                                              APPLE_BT_DIAG_CMD_TIMEOUT_MS);
                        if (!NT_SUCCESS(verSt) && NT_SUCCESS(diagErr)) {
                            diagErr = verSt;
                        }
                    }
                    if (!devCtx->HasBdAddr) {
                        NTSTATUS bdSt = BtDiagSendAndWaitCmd(devCtx,
                                                             BRCM_HCI_OP_READ_BD_ADDR,
                                                             APPLE_BT_DIAG_CMD_TIMEOUT_MS);
                        if (!NT_SUCCESS(bdSt) && NT_SUCCESS(diagErr)) {
                            diagErr = bdSt;
                        }
                    }
                    if (devCtx->HciResetOk && devCtx->HasLocalVer && devCtx->HasBdAddr) {
                        diagErr = STATUS_SUCCESS;
                    }
                }
            }

            WdfSpinLockAcquire(devCtx->IpcLock);
            out->vendor_id      = devCtx->VendorId;
            out->device_id      = devCtx->DeviceId;
            out->fw_staged      = (uint8_t)(devCtx->FwStaged ? 1U : 0U);
            out->patchram_done  = (uint8_t)(devCtx->PatchRamLoaded ? 1U : 0U);
            out->hci_reset_ok   = (uint8_t)(devCtx->HciResetOk ? 1U : 0U);
            out->hci_version    = devCtx->HciVersion;
            out->lmp_subversion = devCtx->LmpSubversion;
            RtlCopyMemory(out->bd_addr, devCtx->BdAddr, 6U);
            out->last_error     = (int32_t)diagErr;
            WdfSpinLockRelease(devCtx->IpcLock);
        }
        WdfWaitLockRelease(g_BtDiagLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    if (IoControlCode == IOCTL_APPLE_BT_DIAG_EXT_STATUS) {
        PAPPLE_BT_DIAG_EXT_STATUS_OUT out = NULL;
        NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(*out),
                                                         (PVOID *)&out,
                                                         NULL);
        if (!NT_SUCCESS(status) || out == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }

        RtlZeroMemory(out, sizeof(*out));
        out->version = APPLE_BT_DIAG_VERSION;

        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        PAPPLE_BT_DEVICE_CONTEXT devCtx = g_ActiveBtDevCtx;
        if (devCtx == NULL) {
            out->last_error = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        } else {
            WdfSpinLockAcquire(devCtx->IpcLock);
            out->vendor_id       = devCtx->VendorId;
            out->device_id       = devCtx->DeviceId;
            out->bar0_len        = devCtx->Bar0.Length;
            out->bar2_len        = devCtx->Bar2.Length;
            out->init_bootstage  = devCtx->InitBootstage;
            out->last_bootstage  = devCtx->LastBootstage;
            out->init_rti_status = devCtx->InitRtiStatus;
            out->last_rti_status = devCtx->LastRtiStatus;
            out->fail_stage      = devCtx->LastFailStage;
            out->fail_ring       = devCtx->LastFailRing;
            out->ctrl_msgs_sent  = devCtx->BtIpc.ctrl_msgs_sent;
            out->ctrl_acks_rcvd  = devCtx->BtIpc.ctrl_acks_rcvd;
            out->ptb_chunks_sent = devCtx->PtbChunksSent;
            out->host_win_size   = devCtx->BtIpc.host_win_size;
            out->ctx_iova        = devCtx->BtIpc.ctx_dma.iova;
            out->fw_iova         = devCtx->LastFwIova;
            out->host_win_base   = devCtx->BtIpc.host_win_base;
            out->rti_booted      = (uint8_t)(devCtx->BtIpc.rti_booted ? 1U : 0U);
            out->rings_ready     = (uint8_t)(devCtx->RingsReady ? 1U : 0U);
            out->fw_is_rti       = (uint8_t)(devCtx->FwIsRti ? 1U : 0U);
            out->flr_attempted   = (uint8_t)(devCtx->FlrAttempted ? 1U : 0U);
            out->last_error      = (int32_t)devCtx->LastError;
            WdfSpinLockRelease(devCtx->IpcLock);
        }
        WdfWaitLockRelease(g_BtDiagLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    if (IoControlCode == IOCTL_APPLE_BT_DIAG_SCAN) {
        PAPPLE_BT_DIAG_SCAN_OUT out = NULL;
        NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(*out),
                                                         (PVOID *)&out,
                                                         NULL);
        if (!NT_SUCCESS(status) || out == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }

        /* Optional input buffer (METHOD_BUFFERED aliases input & output; copy input first!) */
        APPLE_BT_DIAG_SCAN_IN reqIn;
        reqIn.timeout_ms = APPLE_BT_DIAG_SCAN_DEFAULT_MS;
        reqIn.scan_mode  = 0U; /* BLE + Classic Inquiry */
        if (InputBufferLength >= sizeof(APPLE_BT_DIAG_SCAN_IN)) {
            PAPPLE_BT_DIAG_SCAN_IN in = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request,
                                                         sizeof(*in),
                                                         (PVOID *)&in,
                                                         NULL)) &&
                in != NULL) {
                RtlCopyMemory(&reqIn, in, sizeof(reqIn));
            }
        }
        RtlZeroMemory(out, sizeof(*out));

        ULONG timeoutMs = (reqIn.timeout_ms == 0U) ? APPLE_BT_DIAG_SCAN_DEFAULT_MS : reqIn.timeout_ms;
        if (timeoutMs < 200U) {
            timeoutMs = 200U;
        } else if (timeoutMs > APPLE_BT_DIAG_SCAN_MAX_MS) {
            timeoutMs = APPLE_BT_DIAG_SCAN_MAX_MS;
        }

        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        PAPPLE_BT_DEVICE_CONTEXT devCtx = g_ActiveBtDevCtx;
        if (devCtx == NULL) {
            out->status = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        } else if (!devCtx->FwStaged || !devCtx->TransportReady ||
                   !devCtx->BtIpc.initialized || devCtx->DeviceQuiesced ||
                   (devCtx->FwIsRti && !devCtx->PatchRamLoaded)) {
            out->status = (int32_t)(NT_SUCCESS(devCtx->LastError)
                                        ? STATUS_DEVICE_NOT_READY
                                        : devCtx->LastError);
        } else {
            ULONG pendingEvtReads = 0U;
            ULONG pendingAclReads = 0U;
            ULONG pendingScoReads = 0U;
            if (devCtx->PendingEventReadQueue != WDF_NO_HANDLE) {
                (void)WdfIoQueueGetState(devCtx->PendingEventReadQueue, &pendingEvtReads, NULL);
            }
            if (devCtx->PendingAclReadQueue != WDF_NO_HANDLE) {
                (void)WdfIoQueueGetState(devCtx->PendingAclReadQueue, &pendingAclReads, NULL);
            }
            if (devCtx->PendingScoReadQueue != WDF_NO_HANDLE) {
                (void)WdfIoQueueGetState(devCtx->PendingScoReadQueue, &pendingScoReads, NULL);
            }
            ULONG pendingReads = pendingEvtReads + pendingAclReads + pendingScoReads;

            if (pendingReads != 0U) {
                /* Windows BTHPORT actively owns HCI reads: never hijack live events! */
                out->status = (int32_t)STATUS_DEVICE_BUSY;
            } else {
                BOOLEAN doLe      = (reqIn.scan_mode == 0U || reqIn.scan_mode == 1U) ? TRUE : FALSE;
                BOOLEAN doClassic = (reqIn.scan_mode == 0U || reqIn.scan_mode == 2U) ? TRUE : FALSE;
                brcm_status_t startSt = BRCM_OK;

                WdfSpinLockAcquire(devCtx->IpcLock);
                brcm_memzero(&devCtx->ScanList, sizeof(devCtx->ScanList));
                if (doLe) {
                    startSt = brcm_bt_le_scan_start(&devCtx->BtIpc);
                }
                if (startSt == BRCM_OK && doClassic) {
                    uint8_t inqUnits = (uint8_t)((timeoutMs + 1279U) / 1280U);
                    if (inqUnits < 1U) {
                        inqUnits = 1U;
                    } else if (inqUnits > 8U) {
                        inqUnits = 8U;
                    }
                    startSt = brcm_bt_inquiry_start(&devCtx->BtIpc, inqUnits);
                }
                WdfSpinLockRelease(devCtx->IpcLock);

                if (startSt != BRCM_OK) {
                    out->status = (int32_t)BtStatusToNtStatus(startSt);
                } else {
                    BOOLEAN aborted = FALSE;
                    ULONGLONG deadlineTicks = KeQueryInterruptTime() +
                                              ((ULONGLONG)timeoutMs * 10000ULL);
                    while (KeQueryInterruptTime() < deadlineTicks) {
                        ULONG curEvtReads = 0U, curAclReads = 0U, curScoReads = 0U;
                        if (devCtx->PendingEventReadQueue != WDF_NO_HANDLE) {
                            (void)WdfIoQueueGetState(devCtx->PendingEventReadQueue, &curEvtReads, NULL);
                        }
                        if (devCtx->PendingAclReadQueue != WDF_NO_HANDLE) {
                            (void)WdfIoQueueGetState(devCtx->PendingAclReadQueue, &curAclReads, NULL);
                        }
                        if (devCtx->PendingScoReadQueue != WDF_NO_HANDLE) {
                            (void)WdfIoQueueGetState(devCtx->PendingScoReadQueue, &curScoReads, NULL);
                        }
                        if (InterlockedCompareExchange(&devCtx->DiagStopping, 0, 0) != 0 ||
                            !devCtx->TransportReady || devCtx->DeviceQuiesced ||
                            (curEvtReads + curAclReads + curScoReads) != 0U) {
                            aborted = TRUE;
                            break;
                        }

                        BOOLEAN ringEmpty = FALSE;
                        WdfSpinLockAcquire(devCtx->IpcLock);
                        for (ULONG batch = 0; batch < 32U; batch++) {
                            brcm_hci_event_t evt;
                            brcm_status_t est = brcm_bt_process_event(&devCtx->BtIpc, &evt);
                            if (est == BRCM_OK) {
                                BtSnoopHciEventLocked(devCtx, &evt);
                                (void)brcm_bt_scan_ingest_event(&devCtx->ScanList, &evt);
                            } else if (est == BRCM_ERR_RING_EMPTY) {
                                ringEmpty = TRUE;
                                break;
                            } else {
                                ringEmpty = TRUE;
                                break;
                            }
                        }
                        WdfSpinLockRelease(devCtx->IpcLock);

                        if (ringEmpty) {
                            BtDiagSleepMs(10U);
                        }
                    }

                    WdfSpinLockAcquire(devCtx->IpcLock);
                    if (doLe) {
                        (void)brcm_bt_le_scan_stop(&devCtx->BtIpc);
                    }
                    if (doClassic && !devCtx->ScanList.inquiry_complete) {
                        (void)brcm_bt_inquiry_cancel(&devCtx->BtIpc);
                    }

                    uint32_t copied = 0U;
                    for (uint32_t i = 0U;
                         i < devCtx->ScanList.count && i < BRCM_BT_SCAN_MAX_DEVICES &&
                         copied < APPLE_BT_DIAG_MAX_DEVICES;
                         i++) {
                        const brcm_bt_scan_device_t *src = &devCtx->ScanList.devices[i];
                        if (!src->valid) {
                            continue;
                        }
                        PAPPLE_BT_DIAG_DEVICE dst = &out->devices[copied];
                        RtlCopyMemory(dst->bd_addr, src->bd_addr, 6U);
                        dst->rssi      = src->rssi;
                        dst->is_le     = src->is_le;
                        dst->addr_type = src->addr_type;
                        uint8_t nLen   = (src->name_len > 32U) ? 32U : src->name_len;
                        dst->name_len  = nLen;
                        if (nLen > 0U) {
                            RtlCopyMemory(dst->name, src->name, nLen);
                        }
                        copied++;
                    }
                    out->device_count = copied;
                    WdfSpinLockRelease(devCtx->IpcLock);

                    out->status = aborted ? (int32_t)STATUS_CANCELLED : (int32_t)STATUS_SUCCESS;
                }
            }
        }
        WdfWaitLockRelease(g_BtDiagLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
}

/* ==========================================================================
 * WDK -> Freestanding Core Bus Operations Glue
 * ========================================================================== */

static uint32_t BtBusBar0Read32(void *ctx, uint32_t offset)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = (PAPPLE_BT_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar0.VirtBase == NULL ||
        devCtx->Bar0.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar0.Length - sizeof(ULONG))) {
        return 0xFFFFFFFFU;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar0.VirtBase + offset));
}

static void BtBusBar0Write32(void *ctx, uint32_t offset, uint32_t val)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = (PAPPLE_BT_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar0.VirtBase == NULL ||
        devCtx->Bar0.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar0.Length - sizeof(ULONG))) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar0.VirtBase + offset), val);
}

static uint32_t BtBusBar2Read32(void *ctx, uint32_t offset)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = (PAPPLE_BT_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar2.VirtBase == NULL ||
        devCtx->Bar2.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar2.Length - sizeof(ULONG))) {
        return 0xFFFFFFFFU;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset));
}

static void BtBusBar2Write32(void *ctx, uint32_t offset, uint32_t val)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = (PAPPLE_BT_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar2.VirtBase == NULL ||
        devCtx->Bar2.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar2.Length - sizeof(ULONG))) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset), val);
}

static uint32_t BtBusCfgRead32(void *ctx, uint32_t offset)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = (PAPPLE_BT_DEVICE_CONTEXT)ctx;
    ULONG value = 0xFFFFFFFFU;
    if (!devCtx->HasPciBusIf || devCtx->PciBusIf.GetBusData == NULL) {
        return 0xFFFFFFFFU;
    }
    (void)devCtx->PciBusIf.GetBusData(devCtx->PciBusIf.Context,
                                      PCI_WHICHSPACE_CONFIG,
                                      &value,
                                      offset,
                                      sizeof(value));
    return value;
}

static ULONG BtBusCfgWrite32Checked(void *ctx, uint32_t offset, uint32_t val)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = (PAPPLE_BT_DEVICE_CONTEXT)ctx;
    ULONG value = val;
    if (!devCtx->HasPciBusIf || devCtx->PciBusIf.SetBusData == NULL) {
        return 0U;
    }
    return devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context,
                                       PCI_WHICHSPACE_CONFIG,
                                       &value,
                                       offset,
                                       sizeof(value));
}

static void BtBusCfgWrite32(void *ctx, uint32_t offset, uint32_t val)
{
    (void)BtBusCfgWrite32Checked(ctx, offset, val);
}

static void BtBusBarrier(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
#if defined(_M_ARM64) && defined(_ARM64_BARRIER_SY)
    /* Full system-shareable barrier: guarantees Normal RAM descriptor & firmware
     * writes are visible to the outer-shareable PCIe DMA engine before Device-nGnRE
     * BAR0/BAR2 doorbell writes hit the root complex. */
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static void BtBusStallUs(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    if (us >= 1000U && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER delay;
        delay.QuadPart = -10LL * (LONGLONG)us; /* relative 100ns units */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
        return;
    }
    KeStallExecutionProcessor(us);
}

static NTSTATUS BtStatusToNtStatus(brcm_status_t st)
{
    switch (st) {
    case BRCM_OK:              return STATUS_SUCCESS;
    case BRCM_ERR_INVALID_ARG: return STATUS_INVALID_PARAMETER;
    case BRCM_ERR_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case BRCM_ERR_NO_SPACE:    return STATUS_INSUFFICIENT_RESOURCES;
    case BRCM_ERR_DMA_ALIGN:   return STATUS_DATATYPE_MISALIGNMENT;
    case BRCM_ERR_RING_FULL:   return STATUS_DEVICE_BUSY;
    case BRCM_ERR_RING_EMPTY:  return STATUS_NO_MORE_ENTRIES;
    case BRCM_ERR_TIMEOUT:     return STATUS_IO_TIMEOUT;
    default:                   return STATUS_IO_DEVICE_ERROR;
    }
}

/* ==========================================================================
 * Bluetooth PatchRAM (.bin/.hcd) & PTB Firmware Loader
 * ========================================================================== */

static NTSTATUS BtReadSystemFile(
    _In_ PCWSTR Path,
    _In_ SIZE_T MaxBytes,
    _Outptr_result_bytebuffer_(*OutLen) PUCHAR *OutBuf,
    _Out_ SIZE_T *OutLen)
{
    UNICODE_STRING filePath;
    OBJECT_ATTRIBUTES objAttr;
    IO_STATUS_BLOCK iosb;
    HANDLE fileHandle = NULL;
    FILE_STANDARD_INFORMATION fileInfo;
    NTSTATUS status;

    *OutBuf = NULL;
    *OutLen = 0;

    RtlInitUnicodeString(&filePath, Path);
    InitializeObjectAttributes(&objAttr,
                               &filePath,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL,
                               NULL);

    status = ZwCreateFile(&fileHandle,
                          GENERIC_READ | SYNCHRONIZE,
                          &objAttr,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ,
                          FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL,
                          0);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = ZwQueryInformationFile(fileHandle,
                                    &iosb,
                                    &fileInfo,
                                    sizeof(fileInfo),
                                    FileStandardInformation);
    if (!NT_SUCCESS(status) || fileInfo.EndOfFile.QuadPart <= 0 ||
        (SIZE_T)fileInfo.EndOfFile.QuadPart > MaxBytes) {
        ZwClose(fileHandle);
        return NT_SUCCESS(status) ? STATUS_FILE_TOO_LARGE : status;
    }

    SIZE_T byteLen = (SIZE_T)fileInfo.EndOfFile.QuadPart;
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, byteLen, APPLE_BT_POOL_TAG);
    if (buf == NULL) {
        ZwClose(fileHandle);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    LARGE_INTEGER offset;
    offset.QuadPart = 0;
    status = ZwReadFile(fileHandle,
                        NULL,
                        NULL,
                        NULL,
                        &iosb,
                        buf,
                        (ULONG)byteLen,
                        &offset,
                        NULL);
    ZwClose(fileHandle);

    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(buf, APPLE_BT_POOL_TAG);
        return status;
    }

    *OutBuf = buf;
    *OutLen = iosb.Information;
    return STATUS_SUCCESS;
}

static VOID BtFreeFirmwareBlobs(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    DevCtx->BtIpc.hcd_data   = NULL;
    DevCtx->BtIpc.hcd_len    = 0U;
    DevCtx->BtIpc.hcd_offset = 0U;
    DevCtx->FwStaged         = FALSE;
    DevCtx->PatchRamLoaded   = FALSE;
    DevCtx->RingsReady       = FALSE;
    DevCtx->EventMaskSet     = FALSE;

    if (DevCtx->PatchRamBuf != NULL) {
        ExFreePoolWithTag(DevCtx->PatchRamBuf, APPLE_BT_POOL_TAG);
        DevCtx->PatchRamBuf = NULL;
        DevCtx->PatchRamLen = 0;
    }
    if (DevCtx->PtbBuf != NULL) {
        ExFreePoolWithTag(DevCtx->PtbBuf, APPLE_BT_POOL_TAG);
        DevCtx->PtbBuf = NULL;
        DevCtx->PtbLen = 0;
    }
}

static NTSTATUS BtReadFirstSystemFile(
    _In_reads_(PathCount) const PCWSTR *Paths,
    _In_ ULONG PathCount,
    _In_ SIZE_T MaxBytes,
    _Outptr_result_bytebuffer_(*OutLen) PUCHAR *OutBuf,
    _Out_ SIZE_T *OutLen)
{
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    *OutBuf = NULL;
    *OutLen = 0;

    for (ULONG i = 0; i < PathCount; i++) {
        if (Paths[i] == NULL) {
            continue;
        }
        NTSTATUS st = BtReadSystemFile(Paths[i], MaxBytes, OutBuf, OutLen);
        if (NT_SUCCESS(st)) {
            return STATUS_SUCCESS;
        }
        lastStatus = st;
    }
    return lastStatus;
}

typedef struct _BT_REL_FILE_PROBE_CTX {
    SIZE_T   MaxBytes;
    PUCHAR  *OutBuf;
    SIZE_T  *OutLen;
    NTSTATUS LastStatus;
} BT_REL_FILE_PROBE_CTX;

static VOID BtQueryRegStringAsciiOptional(
    _In_ WDFKEY Key,
    _In_ PCWSTR Name,
    _Inout_updates_(OutCap) char *OutAscii,
    _In_ size_t OutCap)
{
    UNICODE_STRING uName;
    UNICODE_STRING uVal;
    WCHAR wbuf[64];
    USHORT byteLen = 0U;

    if (Key == NULL || Name == NULL || OutAscii == NULL || OutCap < 2U) {
        return;
    }

    RtlZeroMemory(wbuf, sizeof(wbuf));
    RtlInitUnicodeString(&uName, Name);
    uVal.Buffer        = wbuf;
    uVal.Length        = 0U;
    uVal.MaximumLength = (USHORT)(sizeof(wbuf) - sizeof(WCHAR));

    if (!NT_SUCCESS(WdfRegistryQueryUnicodeString(Key, &uName, &byteLen, &uVal))) {
        return;
    }

    size_t wchars = (size_t)(uVal.Length / sizeof(WCHAR));
    if (wchars >= (sizeof(wbuf) / sizeof(WCHAR))) {
        wchars = (sizeof(wbuf) / sizeof(WCHAR)) - 1U;
    }
    if (wchars >= OutCap) {
        wchars = OutCap - 1U;
    }
    size_t i = 0U;
    for (; i < wchars; i++) {
        WCHAR ch = wbuf[i];
        if (ch < 0x20 || ch > 0x7E) {
            break;
        }
        OutAscii[i] = (char)ch;
    }
    OutAscii[i] = '\0';
}

static VOID BtQueryBoardHints(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _Out_writes_(CodenameCap) char *OutRegCodename,
    _In_ size_t CodenameCap,
    _Out_writes_(ProdCap) char *OutSmbiosProduct,
    _In_ size_t ProdCap,
    _Out_writes_(SkuCap) char *OutSmbiosSku,
    _In_ size_t SkuCap,
    _Out_writes_(AcpiCap) char *OutAcpiHint,
    _In_ size_t AcpiCap)
{
    OutRegCodename[0]   = '\0';
    OutSmbiosProduct[0] = '\0';
    OutSmbiosSku[0]     = '\0';
    OutAcpiHint[0]      = '\0';

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    DECLARE_CONST_UNICODE_STRING(
        uBiosPath,
        L"\\Registry\\Machine\\HARDWARE\\DESCRIPTION\\System\\BIOS");
    WDFKEY biosKey = NULL;
    if (NT_SUCCESS(WdfRegistryOpenKey(NULL, &uBiosPath, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &biosKey)) &&
        biosKey != NULL) {
        BtQueryRegStringAsciiOptional(biosKey, L"SystemProductName",
                                      OutSmbiosProduct, ProdCap);
        BtQueryRegStringAsciiOptional(biosKey, L"SystemSkuNumber",
                                      OutSmbiosSku, SkuCap);
        WdfRegistryClose(biosKey);
    }

    if (DevCtx != NULL && DevCtx->WdfDevice != NULL) {
        WDFKEY devKey = NULL;
        if (NT_SUCCESS(WdfDeviceOpenRegistryKey(DevCtx->WdfDevice,
                                                PLUGPLAY_REGKEY_DEVICE,
                                                KEY_READ,
                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                &devKey)) &&
            devKey != NULL) {
            BtQueryRegStringAsciiOptional(devKey, L"BoardCodename",
                                          OutRegCodename, CodenameCap);
            BtQueryRegStringAsciiOptional(devKey, L"AcpiBoardHint",
                                          OutAcpiHint, AcpiCap);
            WdfRegistryClose(devKey);
        }

        WDFKEY svcKey = NULL;
        if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
                WdfDeviceGetDriver(DevCtx->WdfDevice),
                KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &svcKey)) &&
            svcKey != NULL) {
            if (OutRegCodename[0] == '\0') {
                BtQueryRegStringAsciiOptional(svcKey, L"BoardCodename",
                                              OutRegCodename, CodenameCap);
            }
            if (OutAcpiHint[0] == '\0') {
                BtQueryRegStringAsciiOptional(svcKey, L"AcpiBoardHint",
                                              OutAcpiHint, AcpiCap);
            }
            WdfRegistryClose(svcKey);
        }
    }
}

static bool BtProbeDriverRelativeFile(const char *RelPath, void *Ctx)
{
    BT_REL_FILE_PROBE_CTX *pctx = (BT_REL_FILE_PROBE_CTX *)Ctx;
    static const WCHAR kDriversPrefix[] = L"\\SystemRoot\\System32\\drivers\\";
    WCHAR ntPath[32 + BRCM_FW_PATH_MAX_CHARS + 1U];
    size_t prefixLen = (sizeof(kDriversPrefix) / sizeof(WCHAR)) - 1U;
    size_t pos = prefixLen;

    if (RelPath == NULL || pctx == NULL || pctx->OutBuf == NULL || pctx->OutLen == NULL) {
        return false;
    }
    brcm_memcpy(ntPath, kDriversPrefix, prefixLen * sizeof(WCHAR));
    for (size_t i = 0U; RelPath[i] != '\0' && pos + 1U < ARRAYSIZE(ntPath); i++) {
        ntPath[pos++] = (WCHAR)(UCHAR)RelPath[i];
    }
    ntPath[pos] = L'\0';

    NTSTATUS st = BtReadSystemFile(ntPath, pctx->MaxBytes, pctx->OutBuf, pctx->OutLen);
    pctx->LastStatus = st;
    return NT_SUCCESS(st) ? true : false;
}

static VOID BtStageFirmwareBlobs(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    static const PCWSTR kFw4387[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-apple,hokkaido-u.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmbt4387c2-apple,hokkaido-u.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-apple,hokkaido.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmbt4387c2-apple,hokkaido.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.hcd",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-apple,hokkaido-m.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-pcie.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmbt4387c2-apple,hokkaido-u.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4387c2-pcie.apple,hokkaido.bin"
    };
    static const PCWSTR kPtb4387[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-apple,hokkaido-u.ptb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmbt4387c2-apple,hokkaido-u.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-apple,hokkaido.ptb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmbt4387c2-apple,hokkaido.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-apple,hokkaido-m.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4387c2-pcie.ptb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmbt4387c2-apple,hokkaido-u.ptb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4387c2-pcie.apple,hokkaido.ptb"
    };

    static const PCWSTR kFw4378[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4378b1-apple,tonga-u.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmbt4378b1-apple,tonga-u.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4378b1-apple,tonga.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.apple,tonga.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.hcd",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4378b1-pcie.apple,tonga.bin"
    };
    static const PCWSTR kPtb4378[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4378b1-apple,tonga-u.ptb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmbt4378b1-apple,tonga-u.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmbt4378b1-apple,tonga.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.apple,tonga.ptb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.ptb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4378b1-pcie.apple,tonga.ptb"
    };

    BtFreeFirmwareBlobs(DevCtx);

    if (DevCtx->DeviceId == BRCM_PCI_DEV_BCM4388_BT) {
        char regCodename[64];
        char smbiosProduct[64];
        char smbiosSku[64];
        char acpiHint[64];
        char matchedPath[BRCM_FW_PATH_MAX_CHARS];
        BT_REL_FILE_PROBE_CTX probeCtx;

        BtQueryBoardHints(DevCtx,
                          regCodename, sizeof(regCodename),
                          smbiosProduct, sizeof(smbiosProduct),
                          smbiosSku, sizeof(smbiosSku),
                          acpiHint, sizeof(acpiHint));

        probeCtx.MaxBytes   = APPLE_BT_MAX_PATCHRAM_BYTES;
        probeCtx.OutBuf     = &DevCtx->PatchRamBuf;
        probeCtx.OutLen     = &DevCtx->PatchRamLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;

        if (!brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_FW, regCodename,
                                         smbiosProduct, smbiosSku, acpiHint,
                                         BtProbeDriverRelativeFile, &probeCtx,
                                         matchedPath, sizeof(matchedPath))) {
            DevCtx->FwStaged  = FALSE;
            DevCtx->LastError = probeCtx.LastStatus;
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt(BT): BCM4388 PatchRAM missing (reg=%s, model=%s, sku=%s, status=0x%08X); continuing with ROM HCI fallback.\n",
                       regCodename[0] ? regCodename : "<none>",
                       smbiosProduct[0] ? smbiosProduct : "<none>",
                       smbiosSku[0] ? smbiosSku : "<none>",
                       probeCtx.LastStatus);
        } else {
            DevCtx->FwStaged  = (DevCtx->PatchRamBuf != NULL && DevCtx->PatchRamLen >= 3U) ? TRUE : FALSE;
            DevCtx->LastError = STATUS_SUCCESS;
        }

        probeCtx.MaxBytes   = APPLE_BT_MAX_PTB_BYTES;
        probeCtx.OutBuf     = &DevCtx->PtbBuf;
        probeCtx.OutLen     = &DevCtx->PtbLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
        (void)brcm_fw_find_4388_candidate(BRCM_FW_BLOB_BT_PTB, regCodename,
                                          smbiosProduct, smbiosSku, acpiHint,
                                          BtProbeDriverRelativeFile, &probeCtx,
                                          matchedPath, sizeof(matchedPath));
        return;
    }

    const PCWSTR *fwPaths  = kFw4387;  ULONG fwCnt  = ARRAYSIZE(kFw4387);
    const PCWSTR *ptbPaths = kPtb4387; ULONG ptbCnt = ARRAYSIZE(kPtb4387);

    if (DevCtx->DeviceId == BRCM_PCI_DEV_BCM4378_BT) {
        fwPaths  = kFw4378;  fwCnt  = ARRAYSIZE(kFw4378);
        ptbPaths = kPtb4378; ptbCnt = ARRAYSIZE(kPtb4378);
    }

    NTSTATUS st = BtReadFirstSystemFile(fwPaths, fwCnt,
                                        APPLE_BT_MAX_PATCHRAM_BYTES,
                                        &DevCtx->PatchRamBuf, &DevCtx->PatchRamLen);
    if (!NT_SUCCESS(st)) {
        DevCtx->FwStaged  = FALSE;
        DevCtx->LastError = st;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt(BT): PatchRAM firmware missing (primary=%ws, status=0x%08X); continuing with ROM HCI fallback.\n",
                   fwPaths[0], st);
    } else {
        DevCtx->FwStaged  = (DevCtx->PatchRamBuf != NULL && DevCtx->PatchRamLen >= 3U) ? TRUE : FALSE;
        DevCtx->LastError = STATUS_SUCCESS;
    }

    /* Optional RF calibration / board parameter table (.ptb) */
    (void)BtReadFirstSystemFile(ptbPaths, ptbCnt, APPLE_BT_MAX_PTB_BYTES,
                                &DevCtx->PtbBuf, &DevCtx->PtbLen);
}

static ULONG BtFindPciCapOffset(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx, _In_ UCHAR TargetCapId);

static VOID BtAssignAsciiRegString(
    _In_ WDFKEY RegKey,
    _In_ PCUNICODE_STRING ValueName,
    _In_reads_(MaxChars) const char *AsciiStr,
    _In_ ULONG MaxChars)
{
    WCHAR wideBuf[BRCM_BT_OTP_MAX_PARAM_LEN + 1U];
    ULONG len = 0U;
    ULONG cap = (MaxChars < BRCM_BT_OTP_MAX_PARAM_LEN) ? MaxChars : (BRCM_BT_OTP_MAX_PARAM_LEN - 1U);
    while (len < cap && AsciiStr[len] != '\0') {
        wideBuf[len] = (WCHAR)(UCHAR)AsciiStr[len];
        len++;
    }
    wideBuf[len] = L'\0';

    UNICODE_STRING uVal;
    uVal.Buffer        = wideBuf;
    uVal.Length        = (USHORT)(len * sizeof(WCHAR));
    uVal.MaximumLength = (USHORT)((len + 1U) * sizeof(WCHAR));
    (void)WdfRegistryAssignUnicodeString(RegKey, ValueName, &uVal);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID BtWriteBthxDiagValues(
    _In_ WDFKEY RegKey,
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    DECLARE_CONST_UNICODE_STRING(uBthxGetVer,      L"DiagBthxGetVer");
    DECLARE_CONST_UNICODE_STRING(uBthxSetVer,      L"DiagBthxSetVer");
    DECLARE_CONST_UNICODE_STRING(uBthxQueryCaps,   L"DiagBthxQueryCaps");
    DECLARE_CONST_UNICODE_STRING(uBthxWriteHci,    L"DiagBthxWriteHci");
    DECLARE_CONST_UNICODE_STRING(uBthxReadHci,     L"DiagBthxReadHci");
    DECLARE_CONST_UNICODE_STRING(uBthxReadEvents,  L"DiagBthxReadEvents");
    DECLARE_CONST_UNICODE_STRING(uBthxReadAcl,     L"DiagBthxReadAcl");
    DECLARE_CONST_UNICODE_STRING(uEvtDrops,        L"DiagEvtDrops");
    DECLARE_CONST_UNICODE_STRING(uEvtEvictions,    L"DiagEvtEvictions");
    DECLARE_CONST_UNICODE_STRING(uAclDrops,        L"DiagAclDrops");
    DECLARE_CONST_UNICODE_STRING(uLastWriteOp,     L"DiagLastWriteOpcode");
    DECLARE_CONST_UNICODE_STRING(uLastCompletedOp, L"DiagLastCompletedOpcode");
    DECLARE_CONST_UNICODE_STRING(uLeCodedStripped, L"DiagLeCodedStripped");
    DECLARE_CONST_UNICODE_STRING(uLeExtAdvFixups,  L"DiagLeExtAdvFixups");
    DECLARE_CONST_UNICODE_STRING(uMsiCount,        L"DiagMsiCount");
    DECLARE_CONST_UNICODE_STRING(uRxEvtInqRes,     L"DiagRxEvtInquiryRes");
    DECLARE_CONST_UNICODE_STRING(uRxEvtInqCmplt,   L"DiagRxEvtInquiryCmplt");
    DECLARE_CONST_UNICODE_STRING(uRxEvtLeAdv,      L"DiagRxEvtLeAdv");
    DECLARE_CONST_UNICODE_STRING(uRxEvtLeExtAdv,   L"DiagRxEvtLeExtAdv");
    DECLARE_CONST_UNICODE_STRING(uRxEvtCmdCmplt,   L"DiagRxEvtCmdCmplt");
    DECLARE_CONST_UNICODE_STRING(uRxEvtCmdStatus,  L"DiagRxEvtCmdStatus");
    DECLARE_CONST_UNICODE_STRING(uRxEvtConnCmplt,  L"DiagRxEvtConnCmplt");
    DECLARE_CONST_UNICODE_STRING(uRxEvtDisconn,    L"DiagRxEvtDisconnCmplt");
    DECLARE_CONST_UNICODE_STRING(uRxEvtLinkKey,    L"DiagRxEvtLinkKey");
    DECLARE_CONST_UNICODE_STRING(uRxCmdErrors,     L"DiagRxCmdErrors");
    DECLARE_CONST_UNICODE_STRING(uEvtBadFormat,    L"DiagEvtBadFormat");
    DECLARE_CONST_UNICODE_STRING(uAclBadFormat,    L"DiagAclBadFormat");
    DECLARE_CONST_UNICODE_STRING(uCompInvalid,     L"DiagCompInvalid");
    DECLARE_CONST_UNICODE_STRING(uLastEvtCode,     L"DiagLastEvtCode");
    DECLARE_CONST_UNICODE_STRING(uLastCmdErr,      L"DiagLastCmdErr");
    DECLARE_CONST_UNICODE_STRING(uLastExtAdvPhys,  L"DiagLastLeExtAdvPhys");
    DECLARE_CONST_UNICODE_STRING(uBdAddrLo,        L"DiagBdAddrLo");
    DECLARE_CONST_UNICODE_STRING(uBdAddrHi,        L"DiagBdAddrHi");
    DECLARE_CONST_UNICODE_STRING(uBdAddrValid,     L"DiagBdAddrValid");
    DECLARE_CONST_UNICODE_STRING(uPtbBytes,        L"DiagPtbBytes");

    ULONG evtDrops = 0U;
    ULONG evtEvictions = 0U;
    ULONG aclDrops = 0U;
    ULONG leCodedStripped = 0U;
    ULONG leExtAdvFixups = 0U;
    ULONG rxEvtInqRes = 0U;
    ULONG rxEvtInqCmplt = 0U;
    ULONG rxEvtLeAdv = 0U;
    ULONG rxEvtLeExtAdv = 0U;
    ULONG rxEvtCmdCmplt = 0U;
    ULONG rxEvtCmdStatus = 0U;
    ULONG rxEvtConnCmplt = 0U;
    ULONG rxEvtDisconn = 0U;
    ULONG rxEvtLinkKey = 0U;
    ULONG rxCmdErrors = 0U;
    ULONG evtBadFormat = 0U;
    ULONG aclBadFormat = 0U;
    ULONG compInvalid = 0U;
    ULONG lastEvtCode = 0U;
    ULONG lastCmdErr = 0U;
    ULONG lastExtAdvPhys = 0U;
    ULONG bdAddrLo = 0U;
    ULONG bdAddrHi = 0U;
    ULONG bdAddrValid = 0U;
    if (DevCtx->IpcLock != WDF_NO_HANDLE) {
        WdfSpinLockAcquire(DevCtx->IpcLock);
        evtDrops        = DevCtx->BtIpc.evt_drops;
        evtEvictions    = DevCtx->BtIpc.evt_evictions;
        aclDrops        = DevCtx->BtIpc.acl_drops;
        leCodedStripped = DevCtx->BtIpc.le_coded_stripped;
        leExtAdvFixups  = DevCtx->BtIpc.le_ext_adv_fixups;
        rxEvtInqRes     = DevCtx->BtIpc.rx_evt_inquiry_res;
        rxEvtInqCmplt   = DevCtx->BtIpc.rx_evt_inquiry_cmplt;
        rxEvtLeAdv      = DevCtx->BtIpc.rx_evt_le_adv;
        rxEvtLeExtAdv   = DevCtx->BtIpc.rx_evt_le_ext_adv;
        rxEvtCmdCmplt   = DevCtx->BtIpc.rx_evt_cmd_cmplt;
        rxEvtCmdStatus  = DevCtx->BtIpc.rx_evt_cmd_status;
        rxEvtConnCmplt  = DevCtx->BtIpc.rx_evt_conn_cmplt;
        rxEvtDisconn    = DevCtx->BtIpc.rx_evt_disconn_cmplt;
        rxEvtLinkKey    = DevCtx->BtIpc.rx_evt_link_key;
        rxCmdErrors     = DevCtx->BtIpc.rx_cmd_errors;
        evtBadFormat    = DevCtx->BtIpc.evt_bad_format;
        aclBadFormat    = DevCtx->BtIpc.acl_bad_format;
        compInvalid     = DevCtx->BtIpc.comp_invalid_entries;
        lastEvtCode     = DevCtx->BtIpc.last_evt_code;
        lastCmdErr      = DevCtx->BtIpc.last_cmd_err;
        lastExtAdvPhys  = DevCtx->BtIpc.last_le_ext_adv_phys;
        if (DevCtx->HasBdAddr) {
            bdAddrLo    = brcm_get_le32(&DevCtx->BdAddr[0]);
            bdAddrHi    = (ULONG)brcm_get_le16(&DevCtx->BdAddr[4]);
            bdAddrValid = brcm_bt_is_valid_bdaddr(&DevCtx->BtIpc, DevCtx->BdAddr) ? 1U : 0U;
        }
        WdfSpinLockRelease(DevCtx->IpcLock);
    }

    (void)WdfRegistryAssignULong(RegKey, &uBthxGetVer,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxGetVer, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uBthxSetVer,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxSetVer, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uBthxQueryCaps,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxQueryCaps, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uBthxWriteHci,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxWriteHci, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uBthxReadHci,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxReadHci, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uBthxReadEvents,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxReadEvents, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uBthxReadAcl,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagBthxReadAcl, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uEvtDrops,        evtDrops);
    (void)WdfRegistryAssignULong(RegKey, &uEvtEvictions,    evtEvictions);
    (void)WdfRegistryAssignULong(RegKey, &uAclDrops,        aclDrops);
    (void)WdfRegistryAssignULong(RegKey, &uLastWriteOp,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagLastWriteOpcode, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uLastCompletedOp,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->DiagLastCompletedOpcode, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uLeCodedStripped, leCodedStripped);
    (void)WdfRegistryAssignULong(RegKey, &uLeExtAdvFixups,  leExtAdvFixups);
    (void)WdfRegistryAssignULong(RegKey, &uMsiCount,
                                 (ULONG)InterlockedCompareExchange(&DevCtx->MsiCount, 0, 0));
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtInqRes,     rxEvtInqRes);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtInqCmplt,   rxEvtInqCmplt);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtLeAdv,      rxEvtLeAdv);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtLeExtAdv,   rxEvtLeExtAdv);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtCmdCmplt,   rxEvtCmdCmplt);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtCmdStatus,  rxEvtCmdStatus);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtConnCmplt,  rxEvtConnCmplt);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtDisconn,    rxEvtDisconn);
    (void)WdfRegistryAssignULong(RegKey, &uRxEvtLinkKey,    rxEvtLinkKey);
    (void)WdfRegistryAssignULong(RegKey, &uRxCmdErrors,     rxCmdErrors);
    (void)WdfRegistryAssignULong(RegKey, &uEvtBadFormat,    evtBadFormat);
    (void)WdfRegistryAssignULong(RegKey, &uAclBadFormat,    aclBadFormat);
    (void)WdfRegistryAssignULong(RegKey, &uCompInvalid,     compInvalid);
    (void)WdfRegistryAssignULong(RegKey, &uLastEvtCode,     lastEvtCode);
    (void)WdfRegistryAssignULong(RegKey, &uLastCmdErr,      lastCmdErr);
    (void)WdfRegistryAssignULong(RegKey, &uLastExtAdvPhys,  lastExtAdvPhys);
    (void)WdfRegistryAssignULong(RegKey, &uBdAddrLo,        bdAddrLo);
    (void)WdfRegistryAssignULong(RegKey, &uBdAddrHi,        bdAddrHi);
    (void)WdfRegistryAssignULong(RegKey, &uBdAddrValid,     bdAddrValid);
    (void)WdfRegistryAssignULong(RegKey, &uPtbBytes,        (ULONG)DevCtx->PtbLen);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID BtFlushBthxDiagRegistry(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFKEY regKey = WDF_NO_HANDLE;
    NTSTATUS st = WdfDeviceOpenRegistryKey(DevCtx->WdfDevice,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_SET_VALUE,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &regKey);
    if (!NT_SUCCESS(st) || regKey == WDF_NO_HANDLE) {
        return;
    }

    BtWriteBthxDiagValues(regKey, DevCtx);
    WdfRegistryClose(regKey);
}

static BOOLEAN BtIsBthxTelemetryMilestone(_In_ LONG Count)
{
    return (Count == 1 || Count == 5 || Count == 20 || Count == 100) ? TRUE : FALSE;
}

static VOID BtScheduleBthxDiagFlush(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->DeviceQuiesced || !DevCtx->DiagRegistryEnabled ||
        DevCtx->BthxDiagWorkItem == WDF_NO_HANDLE) {
        return;
    }
    InterlockedExchange(&DevCtx->BthxDiagDirty, 1);
    WdfWorkItemEnqueue(DevCtx->BthxDiagWorkItem);
}

_Use_decl_annotations_
VOID AppleBtEvtBthxDiagWorkItem(WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    if (device == WDF_NO_HANDLE) {
        return;
    }

    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);
    if (devCtx == NULL) {
        return;
    }

    while (InterlockedExchange(&devCtx->BthxDiagDirty, 0) != 0) {
        if (devCtx->DiagRegistryEnabled) {
            BtFlushBthxDiagRegistry(devCtx);
        }
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID BtPublishDiagRegistry(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFKEY regKey = WDF_NO_HANDLE;
    NTSTATUS st = WdfDeviceOpenRegistryKey(DevCtx->WdfDevice,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_SET_VALUE,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &regKey);
    if (!NT_SUCCESS(st) || regKey == WDF_NO_HANDLE) {
        return;
    }

    DECLARE_CONST_UNICODE_STRING(uInitBs,        L"DiagInitBootstage");
    DECLARE_CONST_UNICODE_STRING(uLastBs,        L"DiagBootstage");
    DECLARE_CONST_UNICODE_STRING(uInitRti,       L"DiagInitRtiStatus");
    DECLARE_CONST_UNICODE_STRING(uLastRti,       L"DiagRtiStatus");
    DECLARE_CONST_UNICODE_STRING(uFailStg,       L"DiagFailStage");
    DECLARE_CONST_UNICODE_STRING(uFailRing,      L"DiagFailRing");
    DECLARE_CONST_UNICODE_STRING(uCtrlMsgs,      L"DiagCtrlMsgs");
    DECLARE_CONST_UNICODE_STRING(uCtrlAcks,      L"DiagCtrlAcks");
    DECLARE_CONST_UNICODE_STRING(uPtbChks,       L"DiagPtbChunks");
    DECLARE_CONST_UNICODE_STRING(uBar0Len,       L"DiagBar0Len");
    DECLARE_CONST_UNICODE_STRING(uBar2Len,       L"DiagBar2Len");
    DECLARE_CONST_UNICODE_STRING(uLastErr,       L"DiagLastError");
    DECLARE_CONST_UNICODE_STRING(uCtxLo,         L"DiagCtxIovaLo");
    DECLARE_CONST_UNICODE_STRING(uCtxHi,         L"DiagCtxIovaHi");
    DECLARE_CONST_UNICODE_STRING(uFwLo,          L"DiagFwIovaLo");
    DECLARE_CONST_UNICODE_STRING(uFwHi,          L"DiagFwIovaHi");
    DECLARE_CONST_UNICODE_STRING(uWinLo,         L"DiagHostWinLo");
    DECLARE_CONST_UNICODE_STRING(uWinHi,         L"DiagHostWinHi");
    DECLARE_CONST_UNICODE_STRING(uWinSz,         L"DiagHostWinSz");
    DECLARE_CONST_UNICODE_STRING(uFlags,         L"DiagFlags");
    DECLARE_CONST_UNICODE_STRING(uPciCmd,        L"DiagPciCmd");
    DECLARE_CONST_UNICODE_STRING(uMsiCtl,        L"DiagMsiCtl");
    DECLARE_CONST_UNICODE_STRING(uMsiAddrLo,     L"DiagMsiAddrLo");
    DECLARE_CONST_UNICODE_STRING(uMsiData,       L"DiagMsiData");
    DECLARE_CONST_UNICODE_STRING(uMsiCount,      L"DiagMsiCount");
    DECLARE_CONST_UNICODE_STRING(uWinRbLo,       L"DiagHostWinRbLo");
    DECLARE_CONST_UNICODE_STRING(uWinRbHi,       L"DiagHostWinRbHi");
    DECLARE_CONST_UNICODE_STRING(uWinRbSz,       L"DiagHostWinRbSz");
    DECLARE_CONST_UNICODE_STRING(uBar2FwLo,      L"DiagBar2FwLo");
    DECLARE_CONST_UNICODE_STRING(uBar2FwHi,      L"DiagBar2FwHi");
    DECLARE_CONST_UNICODE_STRING(uBar2FwSz,      L"DiagBar2FwSz");
    DECLARE_CONST_UNICODE_STRING(uBar2CtxLo,     L"DiagBar2CtxLo");
    DECLARE_CONST_UNICODE_STRING(uBar2CtxHi,     L"DiagBar2CtxHi");
    DECLARE_CONST_UNICODE_STRING(uBar0FwDb,      L"DiagBar0FwDb");
    DECLARE_CONST_UNICODE_STRING(uBar0RtiCtl,    L"DiagBar0RtiCtl");
    DECLARE_CONST_UNICODE_STRING(uBar0SleepCtl,  L"DiagBar0SleepCtl");
    DECLARE_CONST_UNICODE_STRING(uOtpHead,       L"DiagOtpHead");
    DECLARE_CONST_UNICODE_STRING(uOtpParsed,     L"DiagOtpParsed");
    DECLARE_CONST_UNICODE_STRING(uOtpStep,       L"DiagOtpStepping");
    DECLARE_CONST_UNICODE_STRING(uOtpVendor,     L"DiagOtpVendor");
    DECLARE_CONST_UNICODE_STRING(uCfgWin1,       L"DiagCfgWin1");
    DECLARE_CONST_UNICODE_STRING(uCfgWin2,       L"DiagCfgWin2");
    DECLARE_CONST_UNICODE_STRING(uCfgC2Win1,     L"DiagCfgC2Win1");
    DECLARE_CONST_UNICODE_STRING(uCfgC2Win2,     L"DiagCfgC2Win2");
    DECLARE_CONST_UNICODE_STRING(uCfgBar2Win,    L"DiagCfgBar2Win");
    DECLARE_CONST_UNICODE_STRING(uCfgSubsysPre,  L"DiagCfgSubsysPre");
    DECLARE_CONST_UNICODE_STRING(uCfgSubsys,     L"DiagCfgSubsys");
    DECLARE_CONST_UNICODE_STRING(uPcieDevCap,    L"DiagPcieDevCap");
    DECLARE_CONST_UNICODE_STRING(uPcieDevCtl,    L"DiagPcieDevCtl");
    DECLARE_CONST_UNICODE_STRING(uPcieLnkCtl,    L"DiagPcieLnkCtl");
    DECLARE_CONST_UNICODE_STRING(uPmCsr,         L"DiagPmCsr");
    DECLARE_CONST_UNICODE_STRING(uResetMethod,   L"DiagResetMethod");
    DECLARE_CONST_UNICODE_STRING(uResetStatus,   L"DiagResetStatus");
    DECLARE_CONST_UNICODE_STRING(uResetBar0Wr,   L"DiagResetBar0Wr");
    DECLARE_CONST_UNICODE_STRING(uResetSupTypes, L"DiagResetSupTypes");
    DECLARE_CONST_UNICODE_STRING(uDartMode,      L"DiagDartMode");
    DECLARE_CONST_UNICODE_STRING(uDartErr,       L"DiagDartErr");
    DECLARE_CONST_UNICODE_STRING(uDartErrAddr,   L"DiagDartErrAddr");
    DECLARE_CONST_UNICODE_STRING(uDartTcrTtbr,   L"DiagDartTcrTtbr");

    UINT64 ctxIova = DevCtx->BtIpc.ctx_dma.iova;
    UINT64 fwIova  = DevCtx->LastFwIova;
    UINT64 winBase = DevCtx->BtIpc.host_win_base;
    ULONG  flags   = (DevCtx->FwStaged ? 0x01U : 0U) |
                     (DevCtx->FwIsRti ? 0x02U : 0U) |
                     (DevCtx->BtIpc.rti_booted ? 0x04U : 0U) |
                     (DevCtx->RingsReady ? 0x08U : 0U) |
                     (DevCtx->HciResetOk ? 0x10U : 0U) |
                     (DevCtx->HasLocalVer ? 0x20U : 0U) |
                     (DevCtx->HasBdAddr ? 0x40U : 0U) |
                     (DevCtx->FlrAttempted ? 0x80U : 0U) |
                     (DevCtx->BtIpc.windows_reprogrammed ? 0x100U : 0U) |
                     (DevCtx->BtIpc.otp_parsed ? 0x200U : 0U);

    ULONG pciCmd = BtBusCfgRead32(DevCtx, 0x04U);
    ULONG msiCap = BtFindPciCapOffset(DevCtx, 0x05U);
    ULONG msiCtl = 0U, msiAddrLo = 0U, msiData = 0U;
    if (msiCap != 0U && msiCap <= 0xF0U) {
        msiCtl    = BtBusCfgRead32(DevCtx, msiCap);
        msiAddrLo = BtBusCfgRead32(DevCtx, msiCap + 0x04U);
        BOOLEAN is64 = (((msiCtl >> 16) & (1U << 7)) != 0U) ? TRUE : FALSE;
        msiData   = BtBusCfgRead32(DevCtx, msiCap + (is64 ? 0x0CU : 0x08U)) & 0xFFFFU;
    }

    ULONG cfgWin1    = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_BAR0_WINDOW1);
    ULONG cfgWin2    = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_BAR0_WINDOW2);
    ULONG cfgC2Win1  = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW1);
    ULONG cfgC2Win2  = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_BAR0_CORE2_WINDOW2);
    ULONG cfgBar2Win = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_BAR2_WINDOW);
    ULONG cfgSubsys  = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_SUBSYSTEM_CTRL);

    ULONG winRbLo = 0U, winRbHi = 0U, winRbSz = 0U, otpHead = 0U;
    ULONG bar0FwDb = 0U, bar0RtiCtl = 0U, bar0SleepCtl = 0U;
    if (DevCtx->Bar0.VirtBase != NULL && DevCtx->Bar0.Length >= 0x059CU) {
        bar0FwDb     = BtBusBar0Read32(DevCtx, BRCM_BT_BAR0_FW_DOORBELL);
        bar0RtiCtl   = BtBusBar0Read32(DevCtx, BRCM_BT_BAR0_RTI_CONTROL);
        bar0SleepCtl = BtBusBar0Read32(DevCtx, BRCM_BT_BAR0_SLEEP_CONTROL);
        winRbLo      = BtBusBar0Read32(DevCtx, BRCM_BT_BAR0_HOST_WINDOW_LO);
        winRbHi      = BtBusBar0Read32(DevCtx, BRCM_BT_BAR0_HOST_WINDOW_HI);
        winRbSz      = BtBusBar0Read32(DevCtx, BRCM_BT_BAR0_HOST_WINDOW_SZ);
    }
    uint32_t otpOff = brcm_bt_otp_offset_for_dev(&DevCtx->BrcmDev);
    if (DevCtx->Bar0.VirtBase != NULL && DevCtx->Bar0.Length >= (otpOff + 4U)) {
        otpHead = BtBusBar0Read32(DevCtx, otpOff);
    }

    ULONG bar2FwLo = 0U, bar2FwHi = 0U, bar2FwSz = 0U;
    ULONG bar2CtxLo = 0U, bar2CtxHi = 0U;
    uint32_t b2Off = DevCtx->BtIpc.bar2_offset;
    if (DevCtx->Bar2.VirtBase != NULL &&
        DevCtx->Bar2.Length >= (b2Off + BRCM_BT_BAR2_MIN_RTI_SIZE)) {
        bar2FwLo  = BtBusBar2Read32(DevCtx, b2Off + BRCM_BT_BAR2_FW_LO);
        bar2FwHi  = BtBusBar2Read32(DevCtx, b2Off + BRCM_BT_BAR2_FW_HI);
        bar2FwSz  = BtBusBar2Read32(DevCtx, b2Off + BRCM_BT_BAR2_FW_SIZE);
        bar2CtxLo = BtBusBar2Read32(DevCtx, b2Off + BRCM_BT_BAR2_CONTEXT_ADDR_LO);
        bar2CtxHi = BtBusBar2Read32(DevCtx, b2Off + BRCM_BT_BAR2_CONTEXT_ADDR_HI);
    }

    ULONG msiCount = (ULONG)InterlockedCompareExchange(&DevCtx->MsiCount, 0, 0);
    ULONG resetSupTypes = DevCtx->HasResetInterface ? DevCtx->ResetInterface.SupportedResetTypes : 0U;

    (void)WdfRegistryAssignULong(regKey, &uInitBs,        DevCtx->InitBootstage);
    (void)WdfRegistryAssignULong(regKey, &uLastBs,        DevCtx->LastBootstage);
    (void)WdfRegistryAssignULong(regKey, &uInitRti,       DevCtx->InitRtiStatus);
    (void)WdfRegistryAssignULong(regKey, &uLastRti,       DevCtx->LastRtiStatus);
    (void)WdfRegistryAssignULong(regKey, &uFailStg,       DevCtx->LastFailStage);
    (void)WdfRegistryAssignULong(regKey, &uFailRing,      DevCtx->LastFailRing);
    (void)WdfRegistryAssignULong(regKey, &uCtrlMsgs,      DevCtx->BtIpc.ctrl_msgs_sent);
    (void)WdfRegistryAssignULong(regKey, &uCtrlAcks,      DevCtx->BtIpc.ctrl_acks_rcvd);
    (void)WdfRegistryAssignULong(regKey, &uPtbChks,       DevCtx->PtbChunksSent);
    (void)WdfRegistryAssignULong(regKey, &uBar0Len,       DevCtx->Bar0.Length);
    (void)WdfRegistryAssignULong(regKey, &uBar2Len,       DevCtx->Bar2.Length);
    (void)WdfRegistryAssignULong(regKey, &uLastErr,       (ULONG)DevCtx->LastError);
    (void)WdfRegistryAssignULong(regKey, &uCtxLo,         (ULONG)(ctxIova & 0xFFFFFFFFULL));
    (void)WdfRegistryAssignULong(regKey, &uCtxHi,         (ULONG)(ctxIova >> 32));
    (void)WdfRegistryAssignULong(regKey, &uFwLo,          (ULONG)(fwIova & 0xFFFFFFFFULL));
    (void)WdfRegistryAssignULong(regKey, &uFwHi,          (ULONG)(fwIova >> 32));
    (void)WdfRegistryAssignULong(regKey, &uWinLo,         (ULONG)(winBase & 0xFFFFFFFFULL));
    (void)WdfRegistryAssignULong(regKey, &uWinHi,         (ULONG)(winBase >> 32));
    (void)WdfRegistryAssignULong(regKey, &uWinSz,         DevCtx->BtIpc.host_win_size);
    (void)WdfRegistryAssignULong(regKey, &uFlags,         flags);
    (void)WdfRegistryAssignULong(regKey, &uPciCmd,        pciCmd);
    (void)WdfRegistryAssignULong(regKey, &uMsiCtl,        msiCtl);
    (void)WdfRegistryAssignULong(regKey, &uMsiAddrLo,     msiAddrLo);
    (void)WdfRegistryAssignULong(regKey, &uMsiData,       msiData);
    (void)WdfRegistryAssignULong(regKey, &uMsiCount,      msiCount);
    (void)WdfRegistryAssignULong(regKey, &uWinRbLo,       winRbLo);
    (void)WdfRegistryAssignULong(regKey, &uWinRbHi,       winRbHi);
    (void)WdfRegistryAssignULong(regKey, &uWinRbSz,       winRbSz);
    (void)WdfRegistryAssignULong(regKey, &uBar2FwLo,      bar2FwLo);
    (void)WdfRegistryAssignULong(regKey, &uBar2FwHi,      bar2FwHi);
    (void)WdfRegistryAssignULong(regKey, &uBar2FwSz,      bar2FwSz);
    (void)WdfRegistryAssignULong(regKey, &uBar2CtxLo,     bar2CtxLo);
    (void)WdfRegistryAssignULong(regKey, &uBar2CtxHi,     bar2CtxHi);
    (void)WdfRegistryAssignULong(regKey, &uBar0FwDb,      bar0FwDb);
    (void)WdfRegistryAssignULong(regKey, &uBar0RtiCtl,    bar0RtiCtl);
    (void)WdfRegistryAssignULong(regKey, &uBar0SleepCtl,  bar0SleepCtl);
    (void)WdfRegistryAssignULong(regKey, &uOtpHead,       otpHead);
    (void)WdfRegistryAssignULong(regKey, &uOtpParsed,     DevCtx->BtIpc.otp_parsed ? 1U : 0U);
    BtAssignAsciiRegString(regKey, &uOtpStep, DevCtx->BtIpc.otp_stepping, BRCM_BT_OTP_MAX_PARAM_LEN);
    BtAssignAsciiRegString(regKey, &uOtpVendor, DevCtx->BtIpc.otp_vendor, BRCM_BT_OTP_MAX_PARAM_LEN);
    (void)WdfRegistryAssignULong(regKey, &uCfgWin1,       cfgWin1);
    (void)WdfRegistryAssignULong(regKey, &uCfgWin2,       cfgWin2);
    (void)WdfRegistryAssignULong(regKey, &uCfgC2Win1,     cfgC2Win1);
    (void)WdfRegistryAssignULong(regKey, &uCfgC2Win2,     cfgC2Win2);
    (void)WdfRegistryAssignULong(regKey, &uCfgBar2Win,    cfgBar2Win);
    (void)WdfRegistryAssignULong(regKey, &uCfgSubsysPre,  DevCtx->CfgSubsysPre);
    (void)WdfRegistryAssignULong(regKey, &uCfgSubsys,     cfgSubsys);
    (void)WdfRegistryAssignULong(regKey, &uPcieDevCap,    DevCtx->PcieDevCap);
    (void)WdfRegistryAssignULong(regKey, &uPcieDevCtl,    DevCtx->PcieDevCtl);
    (void)WdfRegistryAssignULong(regKey, &uPcieLnkCtl,    DevCtx->PcieLnkCtl);
    (void)WdfRegistryAssignULong(regKey, &uPmCsr,         DevCtx->PmCsr);
    (void)WdfRegistryAssignULong(regKey, &uResetMethod,   DevCtx->ResetMethod);
    (void)WdfRegistryAssignULong(regKey, &uResetStatus,   (ULONG)DevCtx->ResetStatus);
    (void)WdfRegistryAssignULong(regKey, &uResetBar0Wr,   DevCtx->ResetBar0WrBytes);
    (void)WdfRegistryAssignULong(regKey, &uResetSupTypes, resetSupTypes);

    apple_pcie_dart_info_t dartInfo;
    RtlZeroMemory(&dartInfo, sizeof(dartInfo));
    (void)apple_pcie_dart_query_info(&dartInfo);
    ULONGLONG dartErrAddr = (ULONGLONG)dartInfo.err_addr;
    ULONGLONG dartTcrTtbr = (ULONGLONG)dartInfo.tcr_ttbr;
    (void)WdfRegistryAssignULong(regKey, &uDartMode, (ULONG)dartInfo.mode);
    (void)WdfRegistryAssignULong(regKey, &uDartErr,  (ULONG)dartInfo.err_reg);
    (void)WdfRegistryAssignValue(regKey, &uDartErrAddr, REG_QWORD, sizeof(ULONGLONG), &dartErrAddr);
    (void)WdfRegistryAssignValue(regKey, &uDartTcrTtbr, REG_QWORD, sizeof(ULONGLONG), &dartTcrTtbr);
    BtWriteBthxDiagValues(regKey, DevCtx);

    WdfRegistryClose(regKey);
}

static ULONG BtFindPciCapOffset(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx, _In_ UCHAR TargetCapId)
{
    ULONG capOff = BtBusCfgRead32(DevCtx, 0x34U) & 0xFCU;
    for (ULONG hops = 0U; hops < 48U && capOff >= 0x40U && capOff < 0x100U; hops++) {
        ULONG hdr = BtBusCfgRead32(DevCtx, capOff);
        if (hdr == 0U || hdr == 0xFFFFFFFFU) {
            return 0U;
        }
        if ((UCHAR)(hdr & 0xFFU) == TargetCapId) {
            return capOff;
        }
        ULONG nextOff = (hdr >> 8) & 0xFCU;
        if (nextOff == capOff) {
            break;
        }
        capOff = nextOff;
    }
    return 0U;
}

static VOID BtSnapshotPcieCaps(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    ULONG pcieCap = BtFindPciCapOffset(DevCtx, 0x10U);
    if (pcieCap != 0U && pcieCap <= 0xECU) {
        DevCtx->PcieDevCap = BtBusCfgRead32(DevCtx, pcieCap + 0x04U);
        DevCtx->PcieDevCtl = BtBusCfgRead32(DevCtx, pcieCap + 0x08U);
        DevCtx->PcieLnkCtl = BtBusCfgRead32(DevCtx, pcieCap + 0x10U);
    }
    ULONG pmCap = BtFindPciCapOffset(DevCtx, 0x01U);
    if (pmCap != 0U && pmCap <= 0xF8U) {
        DevCtx->PmCsr = BtBusCfgRead32(DevCtx, pmCap + 0x04U);
    }
}

/*
 * Config-preserving Function-1 reset matching upstream Linux hci_bcm4377.c:2315-2338
 * (pci_reset_function_locked -> msleep(100) -> MEM|MASTER -> bcm4377_init_cfg).
 *
 * Safety-hardened for Windows pci.sys:
 *   1. Probes SetBusData write acceptance on BAR0 (0x10) and MSI_ADDR_LO before
 *      issuing any reset; if pci.sys blocks BAR writes, aborts reset safely so
 *      BAR0/BAR2 can never be left zeroed.
 *   2. Uses PCIe FLR if DEVCAP.FLR (BIT 28) is set, else PM D3hot->D0 soft reset
 *      when PMCSR.NoSoftRst (BIT 3) == 0.
 *   3. Polls VID/DID for CRS completion (up to 500 ms), restores PMCSR, BARs,
 *      PCIe caps, MSI (Address/Data before Message Control), and CMD last.
 *   4. Verifies BAR0/BAR2 readbacks after restore, waits 100 ms (hci_bcm4377.c
 *      minimum settle time), and reprograms all 6 BCM4378/4387/4388 PCI config
 *      windows + SUBSYSTEM_CTRL.
 */
static BOOLEAN BtResetFunctionConfigPreserving(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    BtSnapshotPcieCaps(DevCtx);

    ULONG savedHdr[15] = { 0 };
    for (ULONG i = 0U; i < 15U; i++) {
        savedHdr[i] = BtBusCfgRead32(DevCtx, 0x04U + (i * 4U));
    }

    ULONG pmCap = BtFindPciCapOffset(DevCtx, 0x01U);
    ULONG savedPmCsr = (pmCap != 0U && pmCap <= 0xF8U)
                           ? BtBusCfgRead32(DevCtx, pmCap + 0x04U)
                           : 0xFFFFFFFFU;

    ULONG msiCap = BtFindPciCapOffset(DevCtx, 0x05U);
    ULONG savedMsi[5] = { 0U, 0U, 0U, 0U, 0U };
    BOOLEAN msiIs64 = FALSE;
    BOOLEAN msiHasPvm = FALSE;
    if (msiCap != 0U && msiCap <= 0xECU) {
        for (ULONG i = 0U; i < 4U; i++) {
            savedMsi[i] = BtBusCfgRead32(DevCtx, msiCap + (i * 4U));
        }
        if (savedMsi[0] != 0xFFFFFFFFU) {
            ULONG msgCtl = (savedMsi[0] >> 16) & 0xFFFFU;
            msiIs64   = ((msgCtl & (1U << 7)) != 0U) ? TRUE : FALSE;
            msiHasPvm = ((msgCtl & (1U << 8)) != 0U) ? TRUE : FALSE;
            if (msiIs64 && msiHasPvm && msiCap <= 0xE8U) {
                savedMsi[4] = BtBusCfgRead32(DevCtx, msiCap + 0x10U);
            }
        }
    }

    ULONG pcieCap = BtFindPciCapOffset(DevCtx, 0x10U);
    ULONG savedDevCap = 0U, savedDevCtl = 0U, savedLnkCtl = 0U, savedDevCtl2 = 0xFFFFFFFFU;
    BOOLEAN pcieHasV2 = FALSE;
    if (pcieCap != 0U && pcieCap <= 0xECU) {
        ULONG pcieHdr = BtBusCfgRead32(DevCtx, pcieCap);
        savedDevCap = BtBusCfgRead32(DevCtx, pcieCap + 0x04U);
        savedDevCtl = BtBusCfgRead32(DevCtx, pcieCap + 0x08U);
        savedLnkCtl = BtBusCfgRead32(DevCtx, pcieCap + 0x10U);
        if (pcieHdr != 0xFFFFFFFFU && (((pcieHdr >> 16) & 0x0FU) >= 2U) && pcieCap <= 0xD4U) {
            pcieHasV2    = TRUE;
            savedDevCtl2 = BtBusCfgRead32(DevCtx, pcieCap + 0x28U);
        }
    }

    /* Harmless no-op write-permission probe on BAR0 (0x10) and MSI_ADDR_LO */
    ULONG bar0Wr = BtBusCfgWrite32Checked(DevCtx, 0x10U, savedHdr[3]);
    ULONG msiWr  = (msiCap != 0U && msiCap <= 0xECU && savedMsi[0] != 0xFFFFFFFFU)
                       ? BtBusCfgWrite32Checked(DevCtx, msiCap + 0x04U, savedMsi[1])
                       : 4U;
    DevCtx->ResetBar0WrBytes = bar0Wr;

    if (bar0Wr != 4U || msiWr != 4U) {
        DevCtx->ResetMethod = 0U;
        DevCtx->ResetStatus = STATUS_ACCESS_DENIED;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt(BT): Aborting raw Function-1 reset (SetBusData probe bar0Wr=%u msiWr=%u); re-programming windows only\n",
                   bar0Wr, msiWr);
        if (savedHdr[0] != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, 0x04U, (savedHdr[0] & 0xFFFFU) | 0x06U);
        }
        DevCtx->BrcmDev.cur_bar0_win = 0xFFFFFFFFU;
        DevCtx->BrcmDev.cur_wrap_win = 0xFFFFFFFFU;
        (void)brcm_bt_program_windows(&DevCtx->BrcmDev);
        return FALSE;
    }

    const ULONG expectedVidDid = (((ULONG)DevCtx->DeviceId << 16) | (ULONG)DevCtx->VendorId);
    BOOLEAN doFlr = (pcieCap != 0U && savedDevCap != 0xFFFFFFFFU &&
                     (savedDevCap & BRCM_PCI_EXP_DEVCAP_FLR) != 0U)
                        ? TRUE
                        : FALSE;
    BOOLEAN doPmReset = (!doFlr && pmCap != 0U && savedPmCsr != 0xFFFFFFFFU &&
                         (savedPmCsr & 0x0008U) == 0U)
                            ? TRUE
                            : FALSE;

    if (!doFlr && !doPmReset) {
        DevCtx->ResetMethod = 0U;
        DevCtx->ResetStatus = STATUS_NOT_SUPPORTED;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt(BT): Neither PCIe FLR (devcap=0x%08X) nor PM soft-reset (pmcsr=0x%08X) supported\n",
                   savedDevCap, savedPmCsr);
        if (savedHdr[0] != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, 0x04U, (savedHdr[0] & 0xFFFFU) | 0x06U);
        }
        DevCtx->BrcmDev.cur_bar0_win = 0xFFFFFFFFU;
        DevCtx->BrcmDev.cur_wrap_win = 0xFFFFFFFFU;
        (void)brcm_bt_program_windows(&DevCtx->BrcmDev);
        return FALSE;
    }

    DevCtx->FlrAttempted = TRUE;

    if (doFlr) {
        DevCtx->ResetMethod = 1U;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleWlanBt(BT): Executing config-preserving PCIe FLR (devcap=0x%08X pmcsr=0x%08X)\n",
                   savedDevCap, savedPmCsr);

        /* Quiesce Bus Master before waiting for pending transactions */
        if (savedHdr[0] != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, 0x04U, (savedHdr[0] & 0xFFFFU) & ~0x0004U);
        }
        for (ULONG tries = 0U; tries < 100U; tries++) {
            ULONG devCtlSta = BtBusCfgRead32(DevCtx, pcieCap + 0x08U);
            if (devCtlSta == 0xFFFFFFFFU || (devCtlSta & BRCM_PCI_EXP_DEVSTA_TRPND) == 0U) {
                break;
            }
            BtDiagSleepMs(1U);
        }

        /* Assert Initiate FLR (BIT 15 of PCIe Device Control) */
        ULONG flrVal = (savedDevCtl & 0x7FFFU) | BRCM_PCI_EXP_DEVCTL_BCR_FLR;
        BtBusCfgWrite32(DevCtx, pcieCap + 0x08U, flrVal);
        BtBusBarrier(DevCtx);
        BtDiagSleepMs(100U);
    } else {
        DevCtx->ResetMethod = 2U;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleWlanBt(BT): Executing config-preserving PM D3hot->D0 soft reset (pmcsr=0x%08X)\n",
                   savedPmCsr);

        if (savedHdr[0] != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, 0x04U, (savedHdr[0] & 0xFFFFU) & ~0x0004U);
        }
        BtBusCfgWrite32(DevCtx, pmCap + 0x04U, (savedPmCsr & 0xFFFCU) | 0x0003U);
        BtBusBarrier(DevCtx);
        BtDiagSleepMs(15U);
        BtBusCfgWrite32(DevCtx, pmCap + 0x04U, (savedPmCsr & 0xFFFCU));
        BtBusBarrier(DevCtx);
        BtDiagSleepMs(15U);
    }

    /* Poll VID/DID until CRS clears (bounded 500 ms) */
    BOOLEAN devReady = FALSE;
    for (ULONG wait = 0U; wait < 100U; wait++) {
        ULONG vd = BtBusCfgRead32(DevCtx, 0x00U);
        if (vd == expectedVidDid) {
            devReady = TRUE;
            break;
        }
        BtDiagSleepMs(5U);
    }

    /* Ensure PMCSR is in D0 before restoring BARs/MSI/Command */
    if (pmCap != 0U && pmCap <= 0xF8U && savedPmCsr != 0xFFFFFFFFU) {
        BtBusCfgWrite32(DevCtx, pmCap + 0x04U, savedPmCsr & 0xFFFCU);
    }

    /* Restore CacheLine/Latency (0x0C), BAR0..BAR5 (0x10..0x24), IntLine (0x3C) */
    if (savedHdr[2] != 0xFFFFFFFFU) {
        BtBusCfgWrite32(DevCtx, 0x0CU, savedHdr[2]);
    }
    for (ULONG i = 3U; i <= 8U; i++) {
        if (savedHdr[i] != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, 0x04U + (i * 4U), savedHdr[i]);
        }
    }
    if (savedHdr[14] != 0xFFFFFFFFU) {
        BtBusCfgWrite32(DevCtx, 0x3CU, savedHdr[14]);
    }

    /* Restore PCIe Device Control, Link Control, and Device Control 2 */
    if (pcieCap != 0U && pcieCap <= 0xECU) {
        if (savedDevCtl != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, pcieCap + 0x08U, savedDevCtl & 0x7FFFU);
        }
        if (savedLnkCtl != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, pcieCap + 0x10U, savedLnkCtl & 0xFFFFU);
        }
        if (pcieHasV2 && savedDevCtl2 != 0xFFFFFFFFU) {
            BtBusCfgWrite32(DevCtx, pcieCap + 0x28U, savedDevCtl2 & 0xFFFFU);
        }
    }

    /* Restore MSI Address/Data/Mask BEFORE Message Control enable dword */
    if (msiCap != 0U && msiCap <= 0xECU && savedMsi[0] != 0xFFFFFFFFU) {
        BtBusCfgWrite32(DevCtx, msiCap + 0x04U, savedMsi[1]);
        BtBusCfgWrite32(DevCtx, msiCap + 0x08U, savedMsi[2]);
        BtBusCfgWrite32(DevCtx, msiCap + 0x0CU, savedMsi[3]);
        if (msiIs64 && msiHasPvm && msiCap <= 0xE8U) {
            BtBusCfgWrite32(DevCtx, msiCap + 0x10U, savedMsi[4]);
        }
        BtBusCfgWrite32(DevCtx, msiCap + 0x00U, savedMsi[0]);
    }

    /* Restore PCI Command (Memory Space + Bus Master + preserved INTX_DISABLE) LAST */
    if (savedHdr[0] != 0xFFFFFFFFU) {
        BtBusCfgWrite32(DevCtx, 0x04U, (savedHdr[0] & 0xFFFFU) | 0x06U);
    }

    /* Verify hardware accepted BAR0 & BAR2 restoration */
    ULONG rbBar0 = BtBusCfgRead32(DevCtx, 0x10U);
    ULONG rbBar2 = BtBusCfgRead32(DevCtx, 0x18U);
    BOOLEAN barsOk = (devReady &&
                      (rbBar0 & ~0x0FU) == (savedHdr[3] & ~0x0FU) &&
                      (rbBar2 & ~0x0FU) == (savedHdr[5] & ~0x0FU))
                         ? TRUE
                         : FALSE;

    if (!barsOk) {
        DevCtx->ResetStatus = devReady ? STATUS_DEVICE_CONFIGURATION_ERROR : STATUS_IO_TIMEOUT;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleWlanBt(BT): Post-reset BAR verify FAILED (ready=%u bar0=0x%08X/exp 0x%08X bar2=0x%08X/exp 0x%08X)\n",
                   devReady ? 1U : 0U, rbBar0, savedHdr[3], rbBar2, savedHdr[5]);
    } else {
        DevCtx->ResetStatus = STATUS_SUCCESS;
    }

    /* Mandatory 100 ms post-reset settle (Linux hci_bcm4377.c:2328) before BAR access */
    BtDiagSleepMs(100U);
    DevCtx->BrcmDev.cur_bar0_win = 0xFFFFFFFFU;
    DevCtx->BrcmDev.cur_wrap_win = 0xFFFFFFFFU;
    (void)brcm_bt_program_windows(&DevCtx->BrcmDev);
    (void)brcm_bt_verify_windows(&DevCtx->BtIpc);
    return barsOk;
}

/*
 * Synchronously wait for HCI Command Complete during PASSIVE_LEVEL boot bringup
 * (called while TransportReady == FALSE so ISR/DPC does not contend on rings).
 */
static BOOLEAN BtBootWaitCmdComplete(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ uint16_t Opcode,
    _In_ ULONG TimeoutMs,
    _Out_opt_ uint8_t *OutHciStatus)
{
    if (OutHciStatus != NULL) {
        *OutHciStatus = 0xFFU;
    }

    ULONGLONG deadline = KeQueryInterruptTime() + ((ULONGLONG)TimeoutMs * 10000ULL);
    while (KeQueryInterruptTime() < deadline) {
        BOOLEAN ringEmpty = FALSE;
        for (ULONG batch = 0U; batch < 16U; batch++) {
            brcm_hci_event_t evt;
            brcm_status_t est = brcm_bt_process_event(&DevCtx->BtIpc, &evt);
            if (est == BRCM_OK) {
                BtSnoopHciEventLocked(DevCtx, &evt);
                if (evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE &&
                    evt.cmd_opcode == Opcode) {
                    if (OutHciStatus != NULL) {
                        *OutHciStatus = evt.status;
                    }
                    return TRUE;
                }
            } else if (est == BRCM_ERR_RING_EMPTY) {
                ringEmpty = TRUE;
                break;
            } else {
                return FALSE;
            }
        }
        if (ringEmpty) {
            BtDiagSleepMs(2U);
        }
    }
    return FALSE;
}

static VOID BtBootSendPtb(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx->PtbBuf == NULL || DevCtx->PtbLen == 0U) {
        return;
    }

    /* Exact Linux hci_bcm4377.c bcm4378_send_ptb(): 0xCF-byte chunks over HCI 0xFE0D */
    SIZE_T chunks = (DevCtx->PtbLen + BRCM_BT_PTB_CHUNK_SIZE - 1U) / BRCM_BT_PTB_CHUNK_SIZE;
    SIZE_T left = DevCtx->PtbLen;
    UINT32 acked = 0U;

    for (SIZE_T i = 0U; i < chunks; i++) {
        SIZE_T xferLen = (left > BRCM_BT_PTB_CHUNK_SIZE) ? BRCM_BT_PTB_CHUNK_SIZE : left;
        uint16_t blocksLeft = (uint16_t)(chunks - i - 1U);
        brcm_status_t st = brcm_bt_send_ptb_chunk(&DevCtx->BtIpc,
                                                  DevCtx->PtbBuf + (i * BRCM_BT_PTB_CHUNK_SIZE),
                                                  xferLen,
                                                  blocksLeft);
        if (st != BRCM_OK) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt(BT): PTB chunk %Iu/%Iu enqueue failed (%d)\n",
                       i + 1U, chunks, (int)st);
            break;
        }

        uint8_t hciSt = 0xFFU;
        if (!BtBootWaitCmdComplete(DevCtx, BRCM_HCI_OP_BCM_SEND_PTB, 500U, &hciSt)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt(BT): PTB chunk %Iu/%Iu timed out waiting for 0xFE0D ack\n",
                       i + 1U, chunks);
            break;
        }
        if (hciSt != 0U) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt(BT): PTB chunk %Iu/%Iu returned HCI status 0x%02X\n",
                       i + 1U, chunks, (unsigned)hciSt);
            break;
        }
        acked++;
        left -= xferLen;
    }

    DevCtx->PtbChunksSent = acked;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleWlanBt(BT): PTB upload complete (%u/%Iu chunks, %Iu bytes)\n",
               acked, chunks, DevCtx->PtbLen);
}

static VOID BtKickFirmwareDownload(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    DevCtx->HciResetOk         = FALSE;
    DevCtx->PostPatchResetDone = FALSE;
    DevCtx->EventMaskSet       = FALSE;
    DevCtx->HasLocalVer        = FALSE;
    DevCtx->HasBdAddr          = FALSE;
    DevCtx->PatchRamLoaded     = FALSE;
    DevCtx->RingsReady         = FALSE;
    DevCtx->FwIsRti            = FALSE;
    DevCtx->FlrAttempted       = FALSE;
    DevCtx->InitBootstage      = 0U;
    DevCtx->InitRtiStatus      = 0U;
    DevCtx->LastBootstage      = 0U;
    DevCtx->LastRtiStatus      = 0U;
    DevCtx->LastFailStage      = 0U;
    DevCtx->LastFailRing       = 0U;
    DevCtx->PtbChunksSent      = 0U;
    DevCtx->LastFwIova         = 0ULL;
    DevCtx->ResetMethod        = 0U;
    DevCtx->ResetStatus        = STATUS_SUCCESS;
    DevCtx->ResetBar0WrBytes   = 0U;
    DevCtx->CfgSubsysPre       = BtBusCfgRead32(DevCtx, BRCM_BT_PCIECFG_SUBSYSTEM_CTRL);
    BtSnapshotPcieCaps(DevCtx);

    if (DevCtx->PatchRamBuf != NULL && DevCtx->PatchRamLen >= 4U &&
        !brcm_bt_is_hcd_format(DevCtx->PatchRamBuf, DevCtx->PatchRamLen)) {
        /*
         * Apple BCM4378/4387/4388 PCIe RTI binary format (e.g. brcmbt4387c2-apple,hokkaido-u.bin):
         * 1. Hardware-verify all 6 PCI config windows + SUBSYSTEM_CTRL and parse OTP.
         * 2. If bootstage/rti != 0 (dirty warm-boot), run config-preserving Function-1 reset first.
         * 3. Stage firmware into the SAME single-bank contiguous DmaPool tail as ctx_dma & rings
         *    so fw_iova and ctx_dma.iova are guaranteed inside one [bank, bank+0xFFFFFE00] window.
         * 4. Run Linux hci_bcm4377.c BAR2 BOOTSTAGE + RTI 0->1->2; if clean cold bootstage stays 0,
         *    execute config-preserving Function-1 reset (hci_bcm4377.c:2315) + 100 ms settle + retry.
         * 5. Establish Converged IPC rings over Control Ring 0 (1s timeout).
         * 6. Upload PTB (0xFE0D) and run awaited HCI_Reset -> EventMask -> LocalVer -> BD_ADDR.
         */
        DevCtx->FwIsRti = TRUE;

        (void)brcm_bt_verify_windows(&DevCtx->BtIpc);
        (void)brcm_bt_parse_otp(&DevCtx->BtIpc);

        uint32_t initBs = 0U, initRs = 0U;
        brcm_status_t preSt = brcm_bt_read_boot_status(&DevCtx->BtIpc, &initBs, &initRs);
        DevCtx->InitBootstage = initBs;
        DevCtx->InitRtiStatus = initRs;
        if (preSt == BRCM_OK && (initBs != 0U || initRs != 0U)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt(BT): Dirty pre-boot state (bootstage=%u rti=%u); resetting Function 1\n",
                       initBs, initRs);
            (void)BtResetFunctionConfigPreserving(DevCtx);
            if (!DevCtx->BtIpc.otp_parsed) {
                (void)brcm_bt_parse_otp(&DevCtx->BtIpc);
            }
        }

        WDFCOMMONBUFFER fwCb = WDF_NO_HANDLE;
        PUCHAR fwVa = NULL;
        UINT64 fwIova = 0ULL;
        BOOLEAN usedPoolSlice = FALSE;
        BOOLEAN fwDartMapped = FALSE;

        SIZE_T alignedFwLen = brcm_dma_align_up_size(DevCtx->PatchRamLen);
        if (alignedFwLen >= DevCtx->PatchRamLen &&
            alignedFwLen <= brcm_dma_pool_remaining(&DevCtx->DmaPool)) {
            fwVa   = DevCtx->DmaPool.base_vaddr + DevCtx->DmaPool.offset;
            fwIova = DevCtx->DmaPool.base_iova + (UINT64)DevCtx->DmaPool.offset;
            usedPoolSlice = TRUE;
        } else {
            UINT64 fwPa = 0ULL;
            NTSTATUS allocSt = BtAllocAlignedCommonBuf(DevCtx->DmaEnabler,
                                                       alignedFwLen,
                                                       &fwCb,
                                                       &fwVa,
                                                       &fwPa);
            if (!NT_SUCCESS(allocSt)) {
                DevCtx->LastError = allocSt;
                return;
            }
            bool mapped = false;
            fwIova = apple_pcie_dart_map(fwPa, alignedFwLen, &mapped);
            fwDartMapped = mapped ? TRUE : FALSE;
        }

        DevCtx->LastFwIova = fwIova;
        RtlCopyMemory(fwVa, DevCtx->PatchRamBuf, DevCtx->PatchRamLen);
        BtBusBarrier(DevCtx);

        uint32_t bootstage = 0U;
        uint32_t rtiStatus = 0U;
        /* Upstream Linux hci_bcm4377.c uses BCM4377_BOOT_TIMEOUT (5000 ms); BCM4388
         * regularly needs > 2 s on cold RTI boot, so always wait >= 5000 ms on 4388. */
        uint32_t firstTimeoutMs = (DevCtx->FlrAttempted ||
                                   DevCtx->DeviceId == BRCM_PCI_DEV_BCM4388_BT)
                                      ? BRCM_BT_BOOT_TIMEOUT_MS
                                      : 2000U;
        brcm_status_t rtiSt = brcm_bt_rti_boot(&DevCtx->BtIpc,
                                               fwIova,
                                               DevCtx->PatchRamLen,
                                               firstTimeoutMs,
                                               &bootstage,
                                               &rtiStatus);

        /* If cold boot stayed at bootstage==0, execute Linux hci_bcm4377.c:2315
         * Function-1 reset + 100 ms settle + window reprogram and retry full 5s boot. */
        if (rtiSt == BRCM_ERR_TIMEOUT && bootstage == 0U && !DevCtx->FlrAttempted) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt(BT): Cold bootstage stayed 0 after %u ms (subsys=0x%08X->0x%08X); running Function-1 reset + retry\n",
                       firstTimeoutMs, DevCtx->CfgSubsysPre, DevCtx->BtIpc.cfg_subsys_ctrl);
            if (BtResetFunctionConfigPreserving(DevCtx)) {
                if (!DevCtx->BtIpc.otp_parsed) {
                    (void)brcm_bt_parse_otp(&DevCtx->BtIpc);
                }
                BtBusBarrier(DevCtx);
                rtiSt = brcm_bt_rti_boot(&DevCtx->BtIpc,
                                         fwIova,
                                         DevCtx->PatchRamLen,
                                         BRCM_BT_BOOT_TIMEOUT_MS,
                                         &bootstage,
                                         &rtiStatus);
            }
        }

        if (usedPoolSlice) {
            RtlZeroMemory(fwVa, DevCtx->PatchRamLen);
        } else {
            if (fwDartMapped && fwIova != 0ULL) {
                (void)apple_pcie_dart_unmap(fwIova, alignedFwLen);
            }
            if (fwCb != WDF_NO_HANDLE) {
                WdfObjectDelete(fwCb);
            }
        }

        DevCtx->InitBootstage = initBs;
        DevCtx->InitRtiStatus = initRs;
        DevCtx->LastBootstage = bootstage;
        DevCtx->LastRtiStatus = rtiStatus;
        DevCtx->LastFailStage = DevCtx->BtIpc.last_fail_stage;
        DevCtx->LastFailRing  = DevCtx->BtIpc.last_fail_ring;
        DevCtx->LastError     = BtStatusToNtStatus(rtiSt);

        if (rtiSt == BRCM_OK) {
            /* Run Broadcom Converged IPC Control Ring CREATE_COMP / CREATE_XFER handshake */
            brcm_status_t ringSt = brcm_bt_setup_rings(&DevCtx->BtIpc, BRCM_BT_CTRL_TIMEOUT_MS);
            DevCtx->RingsReady     = (ringSt == BRCM_OK) ? TRUE : FALSE;
            DevCtx->PatchRamLoaded = DevCtx->RingsReady;
            DevCtx->LastFailStage  = DevCtx->BtIpc.last_fail_stage;
            DevCtx->LastFailRing   = DevCtx->BtIpc.last_fail_ring;
            DevCtx->LastError      = BtStatusToNtStatus(ringSt);

            if (ringSt == BRCM_OK) {
                /* Exact Linux hci_bcm4377.c order: HCI_Reset -> PTB (0xFE0D) -> EventMask -> Ver -> BD_ADDR */
                uint8_t hciSt = 0xFFU;
                if (brcm_bt_send_hci_reset(&DevCtx->BtIpc) == BRCM_OK &&
                    BtBootWaitCmdComplete(DevCtx, BRCM_HCI_OP_RESET, 1000U, &hciSt) &&
                    hciSt == 0U) {
                    DevCtx->HciResetOk         = TRUE;
                    DevCtx->PostPatchResetDone = TRUE;
                } else {
                    DevCtx->LastFailStage = (UINT32)BRCM_BT_FAIL_HCI_RESET;
                    /* Never leave BtIpc trapped in RESET_SENT when handing off to BTHX */
                    if (DevCtx->BtIpc.state == BRCM_BT_STATE_RESET_SENT) {
                        DevCtx->BtIpc.state          = BRCM_BT_STATE_RINGS_READY;
                        DevCtx->BtIpc.pending_opcode = 0U;
                    }
                }

                BtBootSendPtb(DevCtx);

                if (DevCtx->HciResetOk) {
                    if (brcm_bt_send_set_event_mask(&DevCtx->BtIpc, NULL) == BRCM_OK) {
                        (void)BtBootWaitCmdComplete(DevCtx, BRCM_HCI_OP_SET_EVENT_MASK, 500U, NULL);
                    }
                    if (brcm_bt_send_read_local_version(&DevCtx->BtIpc) == BRCM_OK) {
                        (void)BtBootWaitCmdComplete(DevCtx, BRCM_HCI_OP_READ_LOCAL_VER, 500U, NULL);
                    }
                    if (brcm_bt_send_read_bd_addr(&DevCtx->BtIpc) == BRCM_OK) {
                        (void)BtBootWaitCmdComplete(DevCtx, BRCM_HCI_OP_READ_BD_ADDR, 500U, NULL);
                    }
                    /* Configure WLAN+BT 2.4 GHz RF coexistence on BCM4378/4387/4388 RTI path;
                     * check Command Complete safely without breaking boot if unsupported. */
                    if (brcm_bt_set_coex_mode(&DevCtx->BtIpc, 1U, 0x0FU) == BRCM_OK) {
                        uint8_t coexSt = 0xFFU;
                        BOOLEAN coexOk = BtBootWaitCmdComplete(DevCtx,
                                                               BRCM_HCI_OP_BCM_SET_COEX,
                                                               250U,
                                                               &coexSt);
                        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                                   "AppleWlanBt(BT): RTI coex 0xFC41 completed=%u status=0x%02X\n",
                                   coexOk ? 1U : 0U, (unsigned)coexSt);
                    }
                }
            }

            DbgPrintEx(DPFLTR_IHVDRIVER_ID,
                       (ringSt == BRCM_OK) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                       "AppleWlanBt(BT): RTI+rings (%Iu B, ptb=%Iu B/%u chunks, pool=%u) ctx=0x%llX fw=0x%llX win=0x%llX+%08X bs=%u->%u rti=%u->%u ringsSt=%d fail=%u/%u ctrl=%u/%u reset=%u ver=0x%02X/%04X\n",
                       DevCtx->PatchRamLen, DevCtx->PtbLen, DevCtx->PtbChunksSent,
                       usedPoolSlice ? 1U : 0U,
                       (unsigned long long)DevCtx->BtIpc.ctx_dma.iova,
                       (unsigned long long)fwIova,
                       (unsigned long long)DevCtx->BtIpc.host_win_base,
                       DevCtx->BtIpc.host_win_size,
                       DevCtx->InitBootstage, bootstage,
                       DevCtx->InitRtiStatus, rtiStatus,
                       (int)ringSt, DevCtx->LastFailStage, DevCtx->LastFailRing,
                       DevCtx->BtIpc.ctrl_msgs_sent, DevCtx->BtIpc.ctrl_acks_rcvd,
                       DevCtx->HciResetOk ? 1U : 0U,
                       (unsigned)DevCtx->HciVersion, (unsigned)DevCtx->LmpSubversion);
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleWlanBt(BT): RTI boot FAILED (%Iu B, pool=%u, flr=%u) st=%d failStage=%u bs=%u->%u rti=%u->%u ctx=0x%llX fw=0x%llX win=0x%llX+%08X bar0=%u bar2=%u\n",
                       DevCtx->PatchRamLen, usedPoolSlice ? 1U : 0U,
                       DevCtx->FlrAttempted ? 1U : 0U,
                       (int)rtiSt, DevCtx->LastFailStage,
                       DevCtx->InitBootstage, bootstage,
                       DevCtx->InitRtiStatus, rtiStatus,
                       (unsigned long long)DevCtx->BtIpc.ctx_dma.iova,
                       (unsigned long long)fwIova,
                       (unsigned long long)DevCtx->BtIpc.host_win_base,
                       DevCtx->BtIpc.host_win_size,
                       DevCtx->Bar0.Length, DevCtx->Bar2.Length);
        }
        return;
    }

    /* HCD PatchRAM fallback path over Converged IPC HCI rings */
    (void)brcm_bt_setup_rings(&DevCtx->BtIpc, 250U);
    DevCtx->RingsReady = DevCtx->BtIpc.rings_ready ? TRUE : FALSE;
    (void)brcm_bt_send_hci_reset(&DevCtx->BtIpc);

    /* Briefly poll for Reset Command Complete (bounded 20ms) */
    for (ULONG poll = 0; poll < 20U; poll++) {
        brcm_hci_event_t evt;
        if (brcm_bt_process_event(&DevCtx->BtIpc, &evt) == BRCM_OK) {
            BtSnoopHciEventLocked(DevCtx, &evt);
            if (evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE &&
                evt.cmd_opcode == BRCM_HCI_OP_RESET) {
                break;
            }
        }
        BtBusStallUs(DevCtx, 1000U);
    }

    if (DevCtx->PatchRamBuf != NULL && DevCtx->PatchRamLen >= 3U) {
        brcm_status_t pst = brcm_bt_patchram_begin(&DevCtx->BtIpc,
                                                   DevCtx->PatchRamBuf,
                                                   DevCtx->PatchRamLen);
        if (pst == BRCM_OK) {
            /* Pump synchronous HCD records with bounded timeout; any remaining records
             * complete asynchronously via AppleBtEvtInterruptDpc or WinPE diag poll. */
            ULONG idlePolls = 0U;
            for (ULONG step = 0; step < 1024U && idlePolls < 20U; step++) {
                if (DevCtx->BtIpc.state == BRCM_BT_STATE_READY ||
                    DevCtx->BtIpc.state == BRCM_BT_STATE_ERROR) {
                    break;
                }
                brcm_hci_event_t evt;
                brcm_status_t est = brcm_bt_process_event(&DevCtx->BtIpc, &evt);
                if (est == BRCM_OK) {
                    BtSnoopHciEventLocked(DevCtx, &evt);
                    idlePolls = 0U;
                } else if (est == BRCM_ERR_RING_EMPTY) {
                    idlePolls++;
                    BtBusStallUs(DevCtx, 1000U);
                } else {
                    break;
                }
            }
            DevCtx->PatchRamLoaded = (DevCtx->BtIpc.state == BRCM_BT_STATE_READY) ? TRUE : FALSE;
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                       "AppleWlanBt(BT): PatchRAM staged (%Iu bytes, ptb=%Iu bytes, state=%d, cmds=%u)\n",
                       DevCtx->PatchRamLen, DevCtx->PtbLen,
                       (int)DevCtx->BtIpc.state, DevCtx->BtIpc.hcd_cmds_sent);
        }
    }

    /* Configure Wi-Fi/BT 2.4 GHz RF coexistence */
    (void)brcm_bt_set_coex_mode(&DevCtx->BtIpc, 1U, 0x0FU);
}

/* ==========================================================================
 * KMDF PCIe Bluetooth Device Initialization
 * ========================================================================== */

static NTSTATUS AppleBtEnsureBthxChildPdo(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx);

NTSTATUS AppleBtInitDevice(_Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware               = AppleBtEvtPrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware               = AppleBtEvtReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry                       = AppleBtEvtD0Entry;
    pnpCallbacks.EvtDeviceD0EntryPostInterruptsEnabled  = AppleBtEvtD0EntryPostInterruptsEnabled;
    pnpCallbacks.EvtDeviceD0Exit                        = AppleBtEvtD0Exit;
    pnpCallbacks.EvtDeviceSelfManagedIoInit             = AppleBtEvtSelfManagedIoInit;
    pnpCallbacks.EvtDeviceSelfManagedIoCleanup          = AppleBtEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);
    WdfDeviceInitSetReleaseHardwareOrderOnFailure(
        DeviceInit, WdfReleaseHardwareOrderOnFailureAfterDescendants);

    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, APPLE_BT_DEVICE_CONTEXT);

    WDFDEVICE device = WDF_NO_HANDLE;
    status = WdfDeviceCreate(&DeviceInit, &devAttrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Enforce Apple Silicon DART 16 KiB DMA alignment */
    WdfDeviceSetAlignmentRequirement(device, BRCM_DMA_GRANULE - 1U);

    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);
    RtlZeroMemory(devCtx, sizeof(*devCtx));
    devCtx->WdfDevice         = device;
    devCtx->BthxVersion.Version = 1;

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfSpinLockCreate(&lockAttrs, &devCtx->IpcLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Primary BTHX IOCTL dispatch queue (BTHMINI.SYS sends IRP_MJ_DEVICE_CONTROL; also accept Internal).
     * Must NOT be power-managed: bthmini.sys queries BTHX version & capabilities before child D0 entry.
     * Sequential dispatch serializes non-blocking WRITE_HCI / READ_HCI without blocking (READ_HCI pends
     * on manual queues) so concurrent reads cannot race on evt_q/acl_q order. */
    WDF_IO_QUEUE_CONFIG ioCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ioCfg, WdfIoQueueDispatchSequential);
    ioCfg.PowerManaged               = WdfFalse;
    ioCfg.EvtIoDeviceControl         = AppleBtEvtIoDeviceControl;
    ioCfg.EvtIoInternalDeviceControl = AppleBtEvtIoInternalDeviceControl;
    status = WdfIoQueueCreate(device, &ioCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->IoQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Manual queues for pending IOCTL_BTHX_READ_HCI requests (Events vs ACL per BTHX DDI) */
    WDF_IO_QUEUE_CONFIG readQCfg;
    WDF_IO_QUEUE_CONFIG_INIT(&readQCfg, WdfIoQueueDispatchManual);
    readQCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device,
                              &readQCfg,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &devCtx->PendingEventReadQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&readQCfg, WdfIoQueueDispatchManual);
    readQCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device,
                              &readQCfg,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &devCtx->PendingAclReadQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&readQCfg, WdfIoQueueDispatchManual);
    readQCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device,
                              &readQCfg,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &devCtx->PendingScoReadQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&readQCfg, WdfIoQueueDispatchManual);
    readQCfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device,
                              &readQCfg,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &devCtx->PendingWriteQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Configurable BT sleep/wake, D0 warm-retention & continuous telemetry policies */
    devCtx->D0RetentionEnabled  = TRUE;
    devCtx->WakeCapableEnabled  = FALSE;
    devCtx->DiagRegistryEnabled = FALSE;
    {
        WDFKEY regKey = WDF_NO_HANDLE;
        if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device,
                                                PLUGPLAY_REGKEY_DEVICE,
                                                KEY_QUERY_VALUE,
                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                &regKey)) &&
            regKey != WDF_NO_HANDLE) {
            ULONG regVal = 0UL;
            DECLARE_CONST_UNICODE_STRING(uD0Retain, L"EnableBtD0Retention");
            if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uD0Retain, &regVal))) {
                devCtx->D0RetentionEnabled = (regVal != 0UL) ? TRUE : FALSE;
            }
            DECLARE_CONST_UNICODE_STRING(uWake, L"EnableBtWake");
            if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uWake, &regVal))) {
                devCtx->WakeCapableEnabled = (regVal != 0UL) ? TRUE : FALSE;
            }
            DECLARE_CONST_UNICODE_STRING(uDiagReg, L"EnableDiagRegistry");
            if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uDiagReg, &regVal))) {
                devCtx->DiagRegistryEnabled = (regVal != 0UL) ? TRUE : FALSE;
            }
            WdfRegistryClose(regKey);
        }
    }

    /* Connect MSI interrupt */
    WDF_INTERRUPT_CONFIG irqCfg;
    WDF_INTERRUPT_CONFIG_INIT(&irqCfg, AppleBtEvtInterruptIsr, AppleBtEvtInterruptDpc);
    status = WdfInterruptCreate(device, &irqCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->Interrupt);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Lightweight 15 ms periodic polling fallback for BTHPORT pending reads if MSI is delayed */
    WDF_TIMER_CONFIG timerCfg;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, AppleBtEvtPollTimer, 15U);
    timerCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES timerAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject = device;
    status = WdfTimerCreate(&timerCfg, &timerAttrs, &devCtx->PollTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* PASSIVE_LEVEL work item for milestone-gated BTHX Device Parameters telemetry flushes */
    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleBtEvtBthxDiagWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &wiAttrs, &devCtx->BthxDiagWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /*
     * Enumerate static BTHX child PDO (MS_BTHX_BTHMINI) inside EvtDriverDeviceAdd
     * (canonical KMDF static bus-driver lifecycle). Calling WdfFdoAddStaticChild
     * here ensures KMDF only queries BusRelations AFTER our FDO completes
     * PrepareHardware -> D0EntryPostInterruptsEnabled (RTI boot + rings) ->
     * SelfManagedIoInit -> IRP_MN_START_DEVICE, avoiding PnP start deadlocks!
     */
    NTSTATUS pdoSt = AppleBtEnsureBthxChildPdo(devCtx);
    if (!NT_SUCCESS(pdoSt)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt(BT): Static BTHX child PDO creation failed (0x%08X); continuing FDO-only\n",
                   pdoSt);
    }

    return STATUS_SUCCESS;
}

static BOOLEAN BtIsValidSingleBankDma(_In_ UINT64 BaseIova, _In_ SIZE_T ByteLen)
{
    if (BaseIova == 0ULL || ByteLen == 0U || !brcm_dma_is_aligned(BaseIova)) {
        return FALSE;
    }
    UINT64 endIova = BaseIova + (UINT64)ByteLen;
    if (endIova < BaseIova) {
        return FALSE;
    }
    /* BCM4377/4378/4387/4388 DMA window invariant: entire allocation must sit
     * strictly within ONE 4 GiB bank [bank_base, bank_base + 0xFFFFFE00]. */
    UINT64 bankBase  = BaseIova & ~0xFFFFFFFFULL;
    UINT64 bankLimit = bankBase + (UINT64)BRCM_BT_DMA_MASK;
    return (endIova <= bankLimit) ? TRUE : FALSE;
}

_Success_(NT_SUCCESS(return))
static NTSTATUS BtAllocAlignedCommonBuf(
    _In_ WDFDMAENABLER DmaEnabler,
    _In_ SIZE_T RequestedBytes,
    _Out_ WDFCOMMONBUFFER *OutCommonBuf,
    _Outptr_ PUCHAR *OutVa,
    _Out_ UINT64 *OutIova)
{
    *OutCommonBuf = WDF_NO_HANDLE;
    *OutVa        = NULL;
    *OutIova      = 0ULL;

    /* Hold any colliding buffers temporarily across up to 4 retries so Windows
     * allocates a fresh physical range that does not straddle a 4 GiB bank boundary. */
    WDFCOMMONBUFFER heldBad[4] = { WDF_NO_HANDLE, WDF_NO_HANDLE, WDF_NO_HANDLE, WDF_NO_HANDLE };
    ULONG heldCount = 0U;
    NTSTATUS lastStatus = STATUS_INSUFFICIENT_RESOURCES;

    for (ULONG attempt = 0U; attempt < 4U; attempt++) {
        WDF_COMMON_BUFFER_CONFIG cbCfg;
        WDF_COMMON_BUFFER_CONFIG_INIT(&cbCfg, BRCM_DMA_GRANULE - 1U);

        WDFCOMMONBUFFER cb = WDF_NO_HANDLE;
        NTSTATUS status = WdfCommonBufferCreateWithConfig(DmaEnabler,
                                                          RequestedBytes,
                                                          &cbCfg,
                                                          WDF_NO_OBJECT_ATTRIBUTES,
                                                          &cb);
        if (NT_SUCCESS(status)) {
            PUCHAR va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(cb);
            PHYSICAL_ADDRESS pa = WdfCommonBufferGetAlignedLogicalAddress(cb);
            if (va != NULL && pa.QuadPart != 0LL &&
                BtIsValidSingleBankDma((UINT64)pa.QuadPart, RequestedBytes) &&
                ((((uint64_t)(uintptr_t)va) & 0xFFFULL) == 0ULL)) {
                for (ULONG h = 0U; h < heldCount; h++) {
                    WdfObjectDelete(heldBad[h]);
                }
                *OutCommonBuf = cb;
                *OutVa        = va;
                *OutIova      = (UINT64)pa.QuadPart;
                return STATUS_SUCCESS;
            }
            if (pa.QuadPart != 0LL && !brcm_dma_is_aligned((uint64_t)pa.QuadPart)) {
                /* Windows 4 KiB PAGE_SIZE may satisfy WdfCommonBufferCreateWithConfig
                 * with a 4 KiB-aligned PA; delete and fall through to the +16 KiB
                 * over-allocate-and-align-up fallback immediately. */
                WdfObjectDelete(cb);
                cb = WDF_NO_HANDLE;
            } else {
                if (heldCount < ARRAYSIZE(heldBad)) {
                    heldBad[heldCount++] = cb;
                } else {
                    WdfObjectDelete(cb);
                }
                lastStatus = STATUS_DATATYPE_MISALIGNMENT;
                continue;
            }
        }

        status = WdfCommonBufferCreate(DmaEnabler,
                                       RequestedBytes + BRCM_DMA_GRANULE,
                                       WDF_NO_OBJECT_ATTRIBUTES,
                                       &cb);
        if (!NT_SUCCESS(status)) {
            lastStatus = status;
            break;
        }

        PUCHAR rawVa = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(cb);
        PHYSICAL_ADDRESS rawPa = WdfCommonBufferGetAlignedLogicalAddress(cb);
        if (rawVa == NULL || rawPa.QuadPart == 0LL) {
            WdfObjectDelete(cb);
            lastStatus = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        UINT64 rawIova    = (UINT64)rawPa.QuadPart;
        UINT64 alignDelta = (BRCM_DMA_GRANULE - (rawIova & (UINT64)BRCM_DMA_GRANULE_MASK)) &
                            (UINT64)BRCM_DMA_GRANULE_MASK;
        PUCHAR alignedVa  = rawVa + (SIZE_T)alignDelta;
        UINT64 alignedPa  = rawIova + alignDelta;

        if (BtIsValidSingleBankDma(alignedPa, RequestedBytes) &&
            ((((uint64_t)(uintptr_t)alignedVa) & 0xFFFULL) == 0ULL)) {
            for (ULONG h = 0U; h < heldCount; h++) {
                WdfObjectDelete(heldBad[h]);
            }
            *OutCommonBuf = cb;
            *OutVa        = alignedVa;
            *OutIova      = alignedPa;
            return STATUS_SUCCESS;
        }

        if (heldCount < ARRAYSIZE(heldBad)) {
            heldBad[heldCount++] = cb;
        } else {
            WdfObjectDelete(cb);
        }
        lastStatus = STATUS_DATATYPE_MISALIGNMENT;
    }

    for (ULONG h = 0U; h < heldCount; h++) {
        WdfObjectDelete(heldBad[h]);
    }
    return lastStatus;
}

static VOID BtSelectHwRingConfig(
    _In_ const brcm_dma_pool_t *Pool,
    _Out_ brcm_bt_config_t *OutCfg)
{
    /* Match upstream Linux hci_bcm4377.c (control_ack=32, control_h2d=128,
     * BCM4377_RING_N_ENTRIES=128, HCI_ACL completion=256) whenever our
     * single-bank DMA slab is >= 2 MiB (leaves >= 1.3 MiB tail for RTI FW). */
    if (Pool != NULL && Pool->total_size >= APPLE_BT_DMA_POOL_FALLBACK_BYTES) {
        OutCfg->control_depth      = 32U;
        OutCfg->control_xfer_depth = 128U;
        OutCfg->hci_depth          = 128U;
        OutCfg->acl_depth          = 128U;
        OutCfg->sco_depth          = 128U;
        OutCfg->enable_sco         = true;
    } else {
        brcm_bt_default_config(OutCfg);
    }
}

/* ==========================================================================
 * PrepareHardware / ReleaseHardware
 * ========================================================================== */

_Use_decl_annotations_
NTSTATUS AppleBtEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);

    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);
    NTSTATUS status;

    status = WdfFdoQueryForInterface(Device,
                                     &GUID_BUS_INTERFACE_STANDARD,
                                     (PINTERFACE)&devCtx->PciBusIf,
                                     sizeof(BUS_INTERFACE_STANDARD),
                                     1,
                                     NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    devCtx->HasPciBusIf = TRUE;

    /* Non-fatal query for Windows pci.sys Function-Level Device Reset capability telemetry */
    RtlZeroMemory(&devCtx->ResetInterface, sizeof(devCtx->ResetInterface));
    devCtx->HasResetInterface = FALSE;
    if (NT_SUCCESS(WdfFdoQueryForInterface(Device,
                                           &GUID_DEVICE_RESET_INTERFACE_STANDARD,
                                           (PINTERFACE)&devCtx->ResetInterface,
                                           sizeof(DEVICE_RESET_INTERFACE_STANDARD),
                                           1,
                                           NULL))) {
        devCtx->HasResetInterface = TRUE;
    }

    ULONG vidDid = BtBusCfgRead32(devCtx, 0x00U);
    devCtx->VendorId = (USHORT)(vidDid & 0xFFFFU);
    devCtx->DeviceId = (USHORT)((vidDid >> 16) & 0xFFFFU);

    ULONG memBarIndex = 0;
    ULONG resCount = WdfCmResourceListGetCount(ResourcesTranslated);
    for (ULONG i = 0; i < resCount; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc == NULL || desc->Type != CmResourceTypeMemory) {
            continue;
        }

        /*
         * CRITICAL (Apple Silicon APCIE erratum / ARMv8 S1+S2 combination):
         * Apple Silicon PCIe BAR MMIO32 (0x6C0000000..0x6FFFFFFFF) REQUIRES Device-nGnRE
         * posted writes and raises an asynchronous SError on Device-nGnRnE (PAGE_NOCACHE)!
         * Stage-2 maps MMIO32 as PTE_MEMATTR_DEVICE_nGnRE; mapping Stage-1 as
         * PAGE_WRITECOMBINE (Normal-NC / Device-GRE) combines with Stage-2 Device-nGnRE
         * under ARMv8 Table D8-49 to produce exact hardware Device-nGnRE (non-gathering,
         * non-reordering, early write ack)!
         */
        PUCHAR mapped = (PUCHAR)MmMapIoSpaceEx(desc->u.Memory.Start,
                                               desc->u.Memory.Length,
                                               PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (mapped == NULL) {
            mapped = (PUCHAR)MmMapIoSpaceEx(desc->u.Memory.Start,
                                            desc->u.Memory.Length,
                                            PAGE_READWRITE | PAGE_NOCACHE);
        }
        if (mapped == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (memBarIndex == 0) {
            devCtx->Bar0.PhysBase = desc->u.Memory.Start;
            devCtx->Bar0.Length   = desc->u.Memory.Length;
            devCtx->Bar0.VirtBase = mapped;
        } else if (memBarIndex == 1) {
            devCtx->Bar2.PhysBase = desc->u.Memory.Start;
            devCtx->Bar2.Length   = desc->u.Memory.Length;
            devCtx->Bar2.VirtBase = mapped;
        } else {
            MmUnmapIoSpace(mapped, desc->u.Memory.Length);
        }
        memBarIndex++;
    }

    if (devCtx->Bar0.VirtBase == NULL || devCtx->Bar2.VirtBase == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Guard against translated resource list presenting BAR2 (4/16 MiB) before BAR0 (32/64 KiB) */
    if (devCtx->Bar0.Length >= 0x400000U && devCtx->Bar2.Length <= 0x100000U) {
        APPLE_BT_BAR tmpBar = devCtx->Bar0;
        devCtx->Bar0 = devCtx->Bar2;
        devCtx->Bar2 = tmpBar;
    }

    devCtx->BusOps.bar0_read32  = BtBusBar0Read32;
    devCtx->BusOps.bar0_write32 = BtBusBar0Write32;
    devCtx->BusOps.bar2_read32  = BtBusBar2Read32;
    devCtx->BusOps.bar2_write32 = BtBusBar2Write32;
    devCtx->BusOps.cfg_read32   = BtBusCfgRead32;
    devCtx->BusOps.cfg_write32  = BtBusCfgWrite32;
    devCtx->BusOps.barrier      = BtBusBarrier;
    devCtx->BusOps.stall_us     = BtBusStallUs;

    /* Ensure Memory Space & Bus Master are enabled (Linux hci_bcm4377.c:2330-2333).
     * Do NOT touch PCIe LNKCTL ASPM bits on BCM4378/4387/4388 (Linux disable_aspm is
     * strictly BCM4377-only). Allow 100 ms post-D0 settle before accessing BAR0/BAR2. */
    {
        ULONG cmdSts = BtBusCfgRead32(devCtx, 0x04U);
        if (cmdSts != 0xFFFFFFFFU && ((cmdSts & 0x06U) != 0x06U)) {
            BtBusCfgWrite32(devCtx, 0x04U, (cmdSts & 0xFFFFU) | 0x06U);
        }
    }
    BtDiagSleepMs(100U);

    brcm_status_t bst = brcm_device_init(&devCtx->BrcmDev,
                                         devCtx->VendorId,
                                         devCtx->DeviceId,
                                         devCtx->Bar0.Length,
                                         devCtx->Bar2.Length,
                                         &devCtx->BusOps,
                                         devCtx);
    if (bst != BRCM_OK) {
        return BtStatusToNtStatus(bst);
    }

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfileScatterGather64Duplex, APPLE_BT_DMA_POOL_BYTES);
    status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket64, APPLE_BT_DMA_POOL_BYTES);
        status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    SIZE_T poolBytes = APPLE_BT_DMA_POOL_BYTES;
    PUCHAR va = NULL;
    UINT64 rawPa = 0ULL;
    status = BtAllocAlignedCommonBuf(devCtx->DmaEnabler,
                                     poolBytes,
                                     &devCtx->IpcCommonBuf,
                                     &va,
                                     &rawPa);
    if (!NT_SUCCESS(status)) {
        poolBytes = APPLE_BT_DMA_POOL_FALLBACK_BYTES;
        status = BtAllocAlignedCommonBuf(devCtx->DmaEnabler,
                                         poolBytes,
                                         &devCtx->IpcCommonBuf,
                                         &va,
                                         &rawPa);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Map IPC DMA pool (ctx_dma + rings + RTI FW slice) into 32-bit PCIe DART IOVA
     * on Apple Silicon (M2 dart-apcie0 has BYPASS_SUPPORT=0 and 32-bit VA). */
    bool dartMapped = false;
    UINT64 mappedIova = apple_pcie_dart_map(rawPa, poolBytes, &dartMapped);
    if (!BtIsValidSingleBankDma(mappedIova, poolBytes)) {
        if (dartMapped) {
            (void)apple_pcie_dart_unmap(mappedIova, poolBytes);
            dartMapped = false;
        }
        mappedIova = rawPa;
    }
    devCtx->IpcPoolPa         = rawPa;
    devCtx->IpcPoolIova       = mappedIova;
    devCtx->IpcPoolBytes      = poolBytes;
    devCtx->IpcPoolDartMapped = dartMapped ? TRUE : FALSE;

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleWlanBt(BT): IPC DMA pool %Iu B pa=0x%llX -> iova=0x%llX (dart=%u)\n",
               poolBytes,
               (unsigned long long)rawPa,
               (unsigned long long)mappedIova,
               devCtx->IpcPoolDartMapped ? 1U : 0U);
    if (devCtx->DeviceId == 0x5F72U && mappedIova >= 0x100000000ULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt(BT): WARNING BCM4388 (DEV_5F72) got >4GiB IOVA 0x%llX "
                   "(dart-apcie0 in bypass? BCM4388 RTI requires 32-bit IOVA HI==0)\n",
                   (unsigned long long)mappedIova);
    }

    bst = brcm_dma_pool_init(&devCtx->DmaPool,
                             va,
                             mappedIova,
                             poolBytes);
    if (bst != BRCM_OK) {
        return BtStatusToNtStatus(bst);
    }

    /* Stage Bluetooth RTI/PatchRAM (.bin/.hcd) + PTB blobs BEFORE touching BAR0 IPC
     * registers. Firmware boot itself is deferred to EvtDeviceD0EntryPostInterruptsEnabled
     * so PCIe MSI is 100% enabled in config space before FW_DOORBELL / RTI_CONTROL runs! */
    BtStageFirmwareBlobs(devCtx);
    devCtx->BootAttempted  = FALSE;
    devCtx->TransportReady = FALSE;
    if (devCtx->FwStaged) {
        brcm_bt_config_t btCfg;
        BtSelectHwRingConfig(&devCtx->DmaPool, &btCfg);
        bst = brcm_bt_init(&devCtx->BtIpc, &devCtx->BrcmDev, &devCtx->DmaPool, &btCfg);
        if (bst != BRCM_OK) {
            return BtStatusToNtStatus(bst);
        }
    } else {
        RtlZeroMemory(&devCtx->BtIpc, sizeof(devCtx->BtIpc));
        devCtx->HciResetOk         = FALSE;
        devCtx->PostPatchResetDone = FALSE;
        devCtx->HasLocalVer        = FALSE;
        devCtx->HasBdAddr          = FALSE;
        devCtx->PatchRamLoaded     = FALSE;
    }
    devCtx->DeviceQuiesced = FALSE;
    InterlockedExchange(&devCtx->DiagStopping, 0);

    if (g_BtDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        g_ActiveBtDevCtx = devCtx;
        WdfWaitLockRelease(g_BtDiagLock);
    }
    return STATUS_SUCCESS;
}

static VOID AppleBtDispatchBthxIoctl(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode);

static VOID AppleBtPdoForwardBthx(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ ULONG IoControlCode)
{
    WDFDEVICE pdo = WdfIoQueueGetDevice(Queue);
    PAPPLE_BT_PDO_CONTEXT pdoCtx = AppleBtGetPdoContext(pdo);
    if (pdoCtx == NULL || pdoCtx->ParentFdoCtx == NULL ||
        pdoCtx->ParentFdoCtx->IoQueue == WDF_NO_HANDLE) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_BTHX_GET_VERSION:
    case IOCTL_BTHX_SET_VERSION:
    case IOCTL_BTHX_QUERY_CAPABILITIES:
    case IOCTL_BTHX_WRITE_HCI:
    case IOCTL_BTHX_READ_HCI: {
        /*
         * Forward IOCTL_BTHX_* from child PDO to parent FDO default queue (exact
         * WDK serialhcibus/pdo.c pattern) so IOCTL_BTHX_READ_HCI can legally
         * forward the WDFREQUEST into parent-owned PendingEventReadQueue /
         * PendingAclReadQueue on the same WDFDEVICE!
         */
        WDF_REQUEST_FORWARD_OPTIONS fwdOpts;
        WDF_REQUEST_FORWARD_OPTIONS_INIT(&fwdOpts);
        fwdOpts.Flags = WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET;
        NTSTATUS status = WdfRequestForwardToParentDeviceIoQueue(
            Request, pdoCtx->ParentFdoCtx->IoQueue, &fwdOpts);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
        }
        return;
    }

    default:
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
}

static VOID AppleBtPdoEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    AppleBtPdoForwardBthx(Queue, Request, IoControlCode);
}

static VOID AppleBtPdoEvtIoInternalDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    AppleBtPdoForwardBthx(Queue, Request, IoControlCode);
}

/*
 * Enumerate static BTHX child PDO with Compatible ID "MS_BTHX_BTHMINI" so Windows 11
 * inbox bth.inf binds BTHMINI.SYS / BTHPORT.SYS natively on top of our Converged IPC
 * PCIe Bluetooth transport (matching official Microsoft WDK serialhcibus architecture).
 */
static NTSTATUS AppleBtEnsureBthxChildPdo(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx->BthxChildPdo != WDF_NO_HANDLE) {
        return STATUS_SUCCESS;
    }

    PWDFDEVICE_INIT pdoInit = WdfPdoInitAllocate(DevCtx->WdfDevice);
    if (pdoInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(pdoInit, FILE_DEVICE_BLUETOOTH);

    DECLARE_CONST_UNICODE_STRING(deviceId,   L"APPLEBT\\BCM_PCIE_BTHX");
    DECLARE_CONST_UNICODE_STRING(hardwareId, L"APPLEBT\\MS_BTHX");
    DECLARE_CONST_UNICODE_STRING(compatId,   L"MS_BTHX_BTHMINI");
    DECLARE_CONST_UNICODE_STRING(instanceId, L"0");
    DECLARE_CONST_UNICODE_STRING(descText,   L"Apple Silicon Broadcom Bluetooth 5.3 BTHX Transport");
    DECLARE_CONST_UNICODE_STRING(locText,    L"Apple PCIe Broadcom Converged IPC Bluetooth");

    NTSTATUS status = WdfPdoInitAssignDeviceID(pdoInit, &deviceId);
    if (NT_SUCCESS(status)) {
        status = WdfPdoInitAddHardwareID(pdoInit, &hardwareId);
    }
    if (NT_SUCCESS(status)) {
        status = WdfPdoInitAddCompatibleID(pdoInit, &compatId);
    }
    if (NT_SUCCESS(status)) {
        status = WdfPdoInitAssignInstanceID(pdoInit, &instanceId);
    }
    if (NT_SUCCESS(status)) {
        status = WdfPdoInitAddDeviceText(pdoInit, &descText, &locText, 0x0409U);
    }
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(pdoInit);
        return status;
    }

    WdfPdoInitSetDefaultLocale(pdoInit, 0x0409U);
    WdfPdoInitAllowForwardingRequestToParent(pdoInit);

    WDF_OBJECT_ATTRIBUTES pdoAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&pdoAttrs, APPLE_BT_PDO_CONTEXT);

    WDFDEVICE childPdo = WDF_NO_HANDLE;
    status = WdfDeviceCreate(&pdoInit, &pdoAttrs, &childPdo);
    if (!NT_SUCCESS(status)) {
        if (pdoInit != NULL) {
            WdfDeviceInitFree(pdoInit);
        }
        return status;
    }

    PAPPLE_BT_PDO_CONTEXT pdoCtx = AppleBtGetPdoContext(childPdo);
    pdoCtx->ParentFdoCtx = DevCtx;

    WDF_IO_QUEUE_CONFIG pdoQCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&pdoQCfg, WdfIoQueueDispatchParallel);
    /*
     * Per WDK serialhcibus/pdo.c:743-748: queue MUST NOT be power-managed because
     * BTHMINI.SYS sends IOCTL_BTHX_GET_VERSION / SET_VERSION / QUERY_CAPABILITIES
     * BEFORE the child PDO enters D0 (a power-managed queue can deadlock start).
     * Wire both DeviceControl and InternalDeviceControl to forward to the parent FDO.
     */
    pdoQCfg.PowerManaged               = WdfFalse;
    pdoQCfg.EvtIoDeviceControl         = AppleBtPdoEvtIoDeviceControl;
    pdoQCfg.EvtIoInternalDeviceControl = AppleBtPdoEvtIoInternalDeviceControl;
    status = WdfIoQueueCreate(childPdo, &pdoQCfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(childPdo);
        return status;
    }

    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable         = WdfFalse;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.NoDisplayInUI     = WdfFalse;
    pnpCaps.Address           = 0U;
    pnpCaps.UINumber          = 0U;
    WdfDeviceSetPnpCapabilities(childPdo, &pnpCaps);

    /* Configurable D0/D3 power capabilities synchronized with BTHX IsDeviceWakeCapable */
    WDF_DEVICE_POWER_CAPABILITIES powerCaps;
    WDF_DEVICE_POWER_CAPABILITIES_INIT(&powerCaps);
    powerCaps.DeviceD1   = WdfFalse;
    powerCaps.DeviceD2   = WdfFalse;
    powerCaps.WakeFromD0 = WdfFalse;
    powerCaps.WakeFromD1 = WdfFalse;
    powerCaps.WakeFromD2 = WdfFalse;
    powerCaps.WakeFromD3 = DevCtx->WakeCapableEnabled ? WdfTrue : WdfFalse;
    powerCaps.DeviceState[PowerSystemWorking]   = PowerDeviceD0;
    powerCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemShutdown]  = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(childPdo, &powerCaps);

    status = WdfFdoAddStaticChild(DevCtx->WdfDevice, childPdo);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(childPdo);
        return status;
    }

    DevCtx->BthxChildPdo = childPdo;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleBtEvtSelfManagedIoInit(WDFDEVICE Device)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);
    if (!devCtx->SelfManagedIoStarted) {
        devCtx->SelfManagedIoStarted = TRUE;
        AppleWlanBtOnPnpDeviceStarted();
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleBtEvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);
    if (devCtx->SelfManagedIoStarted) {
        devCtx->SelfManagedIoStarted = FALSE;
        AppleWlanBtOnPnpDeviceStopped();
    }
}

_Use_decl_annotations_
NTSTATUS AppleBtEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);
    devCtx->DeviceQuiesced = FALSE;
    InterlockedExchange(&devCtx->DiagStopping, 0);

    if (PreviousState != WdfPowerDeviceD3Final && devCtx->BrcmDev.initialized) {
        /* Try safe warm resume first if D0Exit retained live Converged IPC rings */
        if (devCtx->WarmRetained && devCtx->BtIpc.initialized && devCtx->RingsReady) {
            if (brcm_bt_resume_check(&devCtx->BtIpc) == BRCM_OK) {
                devCtx->WarmRetained = FALSE;
                devCtx->WarmResumeCount++;
                return STATUS_SUCCESS;
            }
            /* PCIe link dropped or RTI lost state across Dx: fall back to clean cold reload */
            devCtx->WarmRetained = FALSE;
            devCtx->ColdFallbackCount++;
            (void)brcm_bt_shutdown(&devCtx->BtIpc);
        }

        /* Re-program BCM4378/BCM4387/BCM4388 PCIe config windows after D3 resume */
        brcm_status_t winSt = brcm_bt_program_windows(&devCtx->BrcmDev);
        if (winSt != BRCM_OK) {
            devCtx->RingsReady     = FALSE;
            devCtx->PatchRamLoaded = FALSE;
            devCtx->LastError      = BtStatusToNtStatus(winSt);
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleWlanBt(BT): D0Entry brcm_bt_program_windows failed (st=%d nt=0x%08X)\n",
                       (int)winSt, devCtx->LastError);
            return devCtx->LastError;
        }
        if (!devCtx->FwStaged || devCtx->PatchRamBuf == NULL || devCtx->PatchRamLen < 3U) {
            return STATUS_SUCCESS;
        }
        /* TransportReady is FALSE, PollTimer is stopped, and interrupts are not
         * enabled yet during D0Entry; run brcm_bt_init at PASSIVE_LEVEL without
         * holding IpcLock across 624 KiB DMA pool zeroing / 10 ms window settle. */
        brcm_bt_config_t btCfg;
        BtSelectHwRingConfig(&devCtx->DmaPool, &btCfg);
        devCtx->DmaPool.offset     = 0U;
        devCtx->PatchRamLoaded     = FALSE;
        devCtx->RingsReady         = FALSE;
        devCtx->HciResetOk         = FALSE;
        devCtx->PostPatchResetDone = FALSE;
        devCtx->EventMaskSet       = FALSE;
        devCtx->HasLocalVer        = FALSE;
        devCtx->HasBdAddr          = FALSE;
        devCtx->BootAttempted      = FALSE;
        brcm_status_t initSt = brcm_bt_init(&devCtx->BtIpc, &devCtx->BrcmDev, &devCtx->DmaPool, &btCfg);
        if (initSt != BRCM_OK) {
            devCtx->LastError = BtStatusToNtStatus(initSt);
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleWlanBt(BT): D0Entry brcm_bt_init failed (st=%d nt=0x%08X)\n",
                       (int)initSt, devCtx->LastError);
            return devCtx->LastError;
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleBtEvtD0EntryPostInterruptsEnabled(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(PreviousState);

    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);

    /*
     * Runs at PASSIVE_LEVEL immediately after WDF connects & enables PCIe MSI
     * (matching Linux hci_bcm4377.c order: pci_alloc_irq_vectors(MSI) ->
     * bcm4377_boot() -> bcm4377_setup_rti() -> bcm4377_hci_open() -> PTB/HCI)
     * and BEFORE EvtDeviceSelfManagedIoInit enumerates the MS_BTHX_BTHMINI PDO!
     */
    if (devCtx->FwStaged && devCtx->BtIpc.initialized && !devCtx->BootAttempted) {
        devCtx->BootAttempted = TRUE;

        WdfSpinLockAcquire(devCtx->IpcLock);
        if (devCtx->Interrupt != WDF_NO_HANDLE) {
            WdfInterruptAcquireLock(devCtx->Interrupt);
            devCtx->TransportReady = FALSE;
            WdfInterruptReleaseLock(devCtx->Interrupt);
        } else {
            devCtx->TransportReady = FALSE;
        }
        WdfSpinLockRelease(devCtx->IpcLock);

        BtKickFirmwareDownload(devCtx);
        BtPublishDiagRegistry(devCtx);

        if (devCtx->RingsReady) {
            WdfSpinLockAcquire(devCtx->IpcLock);
            if (devCtx->Interrupt != WDF_NO_HANDLE) {
                WdfInterruptAcquireLock(devCtx->Interrupt);
                devCtx->TransportReady = TRUE;
                WdfInterruptReleaseLock(devCtx->Interrupt);
            } else {
                devCtx->TransportReady = TRUE;
            }
            WdfSpinLockRelease(devCtx->IpcLock);
            if (devCtx->PollTimer != WDF_NO_HANDLE && !devCtx->PollTimerRunning) {
                (void)WdfTimerStart(devCtx->PollTimer, WDF_REL_TIMEOUT_IN_MS(15));
                devCtx->PollTimerRunning = TRUE;
            }
        }
    } else if (devCtx->FwStaged && devCtx->BtIpc.initialized && devCtx->RingsReady) {
        /* Warm resume path: live rings survived Dx, re-arm transport & poll timer cleanly */
        WdfSpinLockAcquire(devCtx->IpcLock);
        if (devCtx->Interrupt != WDF_NO_HANDLE) {
            WdfInterruptAcquireLock(devCtx->Interrupt);
            devCtx->TransportReady = TRUE;
            WdfInterruptReleaseLock(devCtx->Interrupt);
        } else {
            devCtx->TransportReady = TRUE;
        }
        WdfSpinLockRelease(devCtx->IpcLock);
        if (devCtx->PollTimer != WDF_NO_HANDLE && !devCtx->PollTimerRunning) {
            (void)WdfTimerStart(devCtx->PollTimer, WDF_REL_TIMEOUT_IN_MS(15));
            devCtx->PollTimerRunning = TRUE;
        }
        BtPublishDiagRegistry(devCtx);
    } else {
        BtPublishDiagRegistry(devCtx);
    }

    return STATUS_SUCCESS;
}

static BOOLEAN BtHasPendingWrites(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->PendingWriteQueue == WDF_NO_HANDLE) {
        return FALSE;
    }
    ULONG queued = 0U;
    (void)WdfIoQueueGetState(DevCtx->PendingWriteQueue, &queued, NULL);
    return (queued > 0U) ? TRUE : FALSE;
}

static VOID BtDrainPendingBthxQueues(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ NTSTATUS CompleteStatus)
{
    if (DevCtx->PendingWriteQueue != WDF_NO_HANDLE) {
        WDFREQUEST req = WDF_NO_HANDLE;
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(DevCtx->PendingWriteQueue, &req))) {
            WdfRequestComplete(req, CompleteStatus);
            req = WDF_NO_HANDLE;
        }
    }
    if (DevCtx->PendingEventReadQueue != WDF_NO_HANDLE) {
        WDFREQUEST req = WDF_NO_HANDLE;
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(DevCtx->PendingEventReadQueue, &req))) {
            WdfRequestComplete(req, CompleteStatus);
            req = WDF_NO_HANDLE;
        }
    }
    if (DevCtx->PendingAclReadQueue != WDF_NO_HANDLE) {
        WDFREQUEST req = WDF_NO_HANDLE;
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(DevCtx->PendingAclReadQueue, &req))) {
            WdfRequestComplete(req, CompleteStatus);
            req = WDF_NO_HANDLE;
        }
    }
    if (DevCtx->PendingScoReadQueue != WDF_NO_HANDLE) {
        WDFREQUEST req = WDF_NO_HANDLE;
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(DevCtx->PendingScoReadQueue, &req))) {
            WdfRequestComplete(req, CompleteStatus);
            req = WDF_NO_HANDLE;
        }
    }
}

_Use_decl_annotations_
NTSTATUS AppleBtEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);

    /* Abort any in-flight WinPE BT diag probe and wait for it to release hardware */
    InterlockedExchange(&devCtx->DiagStopping, 1);
    if (g_BtDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        WdfWaitLockRelease(g_BtDiagLock);
    }

    if (devCtx->PollTimer != WDF_NO_HANDLE && devCtx->PollTimerRunning) {
        (void)WdfTimerStop(devCtx->PollTimer, TRUE);
        devCtx->PollTimerRunning = FALSE;
    }

    /* Atomically quiesce transport under IpcLock + InterruptLock so no concurrent
     * IOCTL_BTHX_WRITE_HCI / READ_HCI / DPC can race with suspend or shutdown! */
    WdfSpinLockAcquire(devCtx->IpcLock);
    if (devCtx->Interrupt != WDF_NO_HANDLE) {
        WdfInterruptAcquireLock(devCtx->Interrupt);
        devCtx->TransportReady = FALSE;
        devCtx->DeviceQuiesced = TRUE;
        WdfInterruptReleaseLock(devCtx->Interrupt);
    } else {
        devCtx->TransportReady = FALSE;
        devCtx->DeviceQuiesced = TRUE;
    }
    WdfSpinLockRelease(devCtx->IpcLock);

    /* Cancel any outstanding BTHMINI READ_HCI / overflow WRITE_HCI requests cleanly */
    BtDrainPendingBthxQueues(devCtx, STATUS_CANCELLED);

    /* Warm D0 retention on non-final Dx: quiesce BT core while preserving Converged IPC
     * rings so D0Entry can resume immediately (falling back to cold reload if link dropped). */
    if (TargetState != WdfPowerDeviceD3Final &&
        devCtx->D0RetentionEnabled &&
        devCtx->RingsReady &&
        devCtx->BtIpc.initialized &&
        brcm_bt_suspend_retain(&devCtx->BtIpc) == BRCM_OK) {
        devCtx->WarmRetained = TRUE;
        if (devCtx->BthxDiagWorkItem != WDF_NO_HANDLE) {
            WdfWorkItemFlush(devCtx->BthxDiagWorkItem);
        }
        return STATUS_SUCCESS;
    }

    devCtx->WarmRetained = FALSE;

    /* Quiesce BT core via real BAR0_SLEEP_CONTROL & clear host DMA window;
     * let pci.sys own PCIe D-state / FLR so BARs/MSI are never wiped blindly. */
    (void)brcm_bt_shutdown(&devCtx->BtIpc);
    devCtx->RingsReady = FALSE;
    if (devCtx->BthxDiagWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemFlush(devCtx->BthxDiagWorkItem);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleBtEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(Device);

    /* Detach active diagnostic pointer before quiescing or unmapping hardware */
    InterlockedExchange(&devCtx->DiagStopping, 1);
    if (g_BtDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_BtDiagLock, NULL);
        if (g_ActiveBtDevCtx == devCtx) {
            g_ActiveBtDevCtx = NULL;
        }
        WdfWaitLockRelease(g_BtDiagLock);
    }

    if (devCtx->PollTimer != WDF_NO_HANDLE && devCtx->PollTimerRunning) {
        (void)WdfTimerStop(devCtx->PollTimer, TRUE);
        devCtx->PollTimerRunning = FALSE;
    }

    BOOLEAN wasQuiesced = FALSE;
    WdfSpinLockAcquire(devCtx->IpcLock);
    wasQuiesced = devCtx->DeviceQuiesced;
    if (devCtx->Interrupt != WDF_NO_HANDLE) {
        WdfInterruptAcquireLock(devCtx->Interrupt);
        devCtx->TransportReady = FALSE;
        devCtx->DeviceQuiesced = TRUE;
        WdfInterruptReleaseLock(devCtx->Interrupt);
    } else {
        devCtx->TransportReady = FALSE;
        devCtx->DeviceQuiesced = TRUE;
    }
    WdfSpinLockRelease(devCtx->IpcLock);

    BtDrainPendingBthxQueues(devCtx, STATUS_CANCELLED);

    if (!wasQuiesced) {
        (void)brcm_bt_shutdown(&devCtx->BtIpc);
    }
    if (devCtx->BthxDiagWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemFlush(devCtx->BthxDiagWorkItem);
    }
    devCtx->BrcmDev.initialized = false;
    BtFreeFirmwareBlobs(devCtx);

    /* Unmap EL2 PCIe DART IOVA before deleting common buffer & DMA enabler */
    if (devCtx->IpcPoolDartMapped && devCtx->IpcPoolIova != 0ULL && devCtx->IpcPoolBytes > 0U) {
        (void)apple_pcie_dart_unmap(devCtx->IpcPoolIova, devCtx->IpcPoolBytes);
        devCtx->IpcPoolDartMapped = FALSE;
    }
    if (devCtx->IpcCommonBuf != WDF_NO_HANDLE) {
        WdfObjectDelete(devCtx->IpcCommonBuf);
        devCtx->IpcCommonBuf = WDF_NO_HANDLE;
    }
    devCtx->IpcPoolPa    = 0ULL;
    devCtx->IpcPoolIova  = 0ULL;
    devCtx->IpcPoolBytes = 0U;

    if (devCtx->DmaEnabler != WDF_NO_HANDLE) {
        WdfObjectDelete(devCtx->DmaEnabler);
        devCtx->DmaEnabler = WDF_NO_HANDLE;
    }

    if (devCtx->Bar2.VirtBase != NULL) {
        MmUnmapIoSpace(devCtx->Bar2.VirtBase, devCtx->Bar2.Length);
        devCtx->Bar2.VirtBase = NULL;
        devCtx->Bar2.Length   = 0;
    }
    if (devCtx->Bar0.VirtBase != NULL) {
        MmUnmapIoSpace(devCtx->Bar0.VirtBase, devCtx->Bar0.Length);
        devCtx->Bar0.VirtBase = NULL;
        devCtx->Bar0.Length   = 0;
    }
    if (devCtx->HasResetInterface && devCtx->ResetInterface.InterfaceDereference != NULL) {
        devCtx->ResetInterface.InterfaceDereference(devCtx->ResetInterface.Context);
        devCtx->HasResetInterface = FALSE;
    }
    if (devCtx->HasPciBusIf && devCtx->PciBusIf.InterfaceDereference != NULL) {
        devCtx->PciBusIf.InterfaceDereference(devCtx->PciBusIf.Context);
        devCtx->HasPciBusIf = FALSE;
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Windows BTHX HCI Transport IOCTLs (CMD / ACL / SCO / EVT)
 *
 * Per Windows 11 bthxddi.h and bthmini.sys:
 *   - All IOCTL_BTHX_* codes use METHOD_NEITHER over IRP_MJ_DEVICE_CONTROL.
 *   - BTHMINI.SYS issues kernel-mode requests with Type3InputBuffer (input)
 *     and Irp->UserBuffer (output). Standard WdfRequestRetrieve{In,Out}putBuffer
 *     fails METHOD_NEITHER IRPs with STATUS_INVALID_DEVICE_REQUEST.
 * ========================================================================== */

_Success_(NT_SUCCESS(return))
static NTSTATUS BtRetrieveBthxInputBuffer(
    _In_ WDFREQUEST Request,
    _In_ SIZE_T MinBytes,
    _Outptr_result_bytebuffer_(*OutLen) PVOID *OutBuf,
    _Out_opt_ SIZE_T *OutLen)
{
    *OutBuf = NULL;
    if (OutLen != NULL) {
        *OutLen = 0U;
    }

    PIRP irp = WdfRequestWdmGetIrp(Request);
    if (irp != NULL) {
        PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
        if (sl != NULL &&
            METHOD_FROM_CTL_CODE(sl->Parameters.DeviceIoControl.IoControlCode) == METHOD_NEITHER) {
            if (irp->RequestorMode != KernelMode) {
                return STATUS_ACCESS_DENIED;
            }
            SIZE_T len = (SIZE_T)sl->Parameters.DeviceIoControl.InputBufferLength;
            PVOID ptr  = sl->Parameters.DeviceIoControl.Type3InputBuffer;
            if (len < MinBytes) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            if (MinBytes > 0U && ptr == NULL) {
                return STATUS_INVALID_PARAMETER;
            }
            *OutBuf = ptr;
            if (OutLen != NULL) {
                *OutLen = len;
            }
            return STATUS_SUCCESS;
        }
    }

    return WdfRequestRetrieveInputBuffer(Request, MinBytes, OutBuf, OutLen);
}

_Success_(NT_SUCCESS(return))
static NTSTATUS BtRetrieveBthxOutputBuffer(
    _In_ WDFREQUEST Request,
    _In_ SIZE_T MinBytes,
    _Outptr_result_bytebuffer_(*OutLen) PVOID *OutBuf,
    _Out_opt_ SIZE_T *OutLen)
{
    *OutBuf = NULL;
    if (OutLen != NULL) {
        *OutLen = 0U;
    }

    PIRP irp = WdfRequestWdmGetIrp(Request);
    if (irp != NULL) {
        PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
        if (sl != NULL &&
            METHOD_FROM_CTL_CODE(sl->Parameters.DeviceIoControl.IoControlCode) == METHOD_NEITHER) {
            if (irp->RequestorMode != KernelMode) {
                return STATUS_ACCESS_DENIED;
            }
            SIZE_T len = (SIZE_T)sl->Parameters.DeviceIoControl.OutputBufferLength;
            PVOID ptr  = irp->UserBuffer;
            if (len < MinBytes) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            if (MinBytes > 0U && ptr == NULL) {
                return STATUS_INVALID_PARAMETER;
            }
            *OutBuf = ptr;
            if (OutLen != NULL) {
                *OutLen = len;
            }
            return STATUS_SUCCESS;
        }
    }

    return WdfRequestRetrieveOutputBuffer(Request, MinBytes, OutBuf, OutLen);
}

static BOOLEAN BtTryCompleteOneEventRead(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    WDFREQUEST req = WDF_NO_HANDLE;
    NTSTATUS completeSt = STATUS_SUCCESS;
    SIZE_T bytesOut = 0U;
    BOOLEAN hasCompletedOp = FALSE;
    uint16_t completedOp = 0U;

    WdfSpinLockAcquire(DevCtx->IpcLock);
    if (!DevCtx->TransportReady || DevCtx->DeviceQuiesced || !DevCtx->BtIpc.initialized) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    /* Peek exact event wire length BEFORE retrieving an IRP or dequeuing from evt_q
     * so an undersized caller buffer can never lose an HCI event! */
    uint16_t peekLen = 0U;
    if (!brcm_bt_peek_event_len(&DevCtx->BtIpc, &peekLen)) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    NTSTATUS status = WdfIoQueueRetrieveNextRequest(DevCtx->PendingEventReadQueue, &req);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = NULL;
    SIZE_T outLen = 0U;
    status = BtRetrieveBthxOutputBuffer(req,
                                        sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
                                        (PVOID *)&outCtx,
                                        &outLen);
    if (!NT_SUCCESS(status) || outCtx == NULL) {
        completeSt = NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    } else {
        SIZE_T payloadCap = outLen - FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
        if ((SIZE_T)peekLen > payloadCap) {
            /* Leave event intact in evt_q and reject only the undersized IRP */
            completeSt = STATUS_BUFFER_TOO_SMALL;
        } else {
            brcm_hci_event_t evt;
            brcm_status_t bst = brcm_bt_process_event(&DevCtx->BtIpc, &evt);
            if (bst == BRCM_OK) {
                BtSnoopHciEventLocked(DevCtx, &evt);
                if (evt.event_code == BRCM_HCI_EVT_CMD_COMPLETE ||
                    evt.event_code == BRCM_HCI_EVT_CMD_STATUS) {
                    hasCompletedOp = TRUE;
                    completedOp    = evt.cmd_opcode;
                }
                SIZE_T needed = 2U + (SIZE_T)evt.param_len;
                if (needed <= payloadCap) {
                    outCtx->Type    = HciPacketEvent;
                    outCtx->DataLen = (ULONG)needed;
                    outCtx->Data[0] = evt.event_code;
                    outCtx->Data[1] = evt.param_len;
                    if (evt.param_len > 0U) {
                        RtlCopyMemory(&outCtx->Data[2], evt.params, evt.param_len);
                    }
                    bytesOut   = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + needed;
                    completeSt = STATUS_SUCCESS;
                } else {
                    completeSt = STATUS_BUFFER_TOO_SMALL;
                }
            } else {
                WdfSpinLockRelease(DevCtx->IpcLock);
                status = WdfRequestRequeue(req);
                if (!NT_SUCCESS(status)) {
                    WdfRequestComplete(req, status);
                }
                return FALSE;
            }
        }
    }
    WdfSpinLockRelease(DevCtx->IpcLock);

    if (NT_SUCCESS(completeSt) && bytesOut > 0U) {
        if (hasCompletedOp) {
            InterlockedExchange(&DevCtx->DiagLastCompletedOpcode, (LONG)completedOp);
        }
        LONG evtCount = InterlockedIncrement(&DevCtx->DiagBthxReadEvents);
        if (DevCtx->DiagRegistryEnabled) {
            InterlockedExchange(&DevCtx->BthxDiagDirty, 1);
            if (BtIsBthxTelemetryMilestone(evtCount)) {
                BtScheduleBthxDiagFlush(DevCtx);
            }
        }
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, bytesOut);
        return TRUE;
    }

    WdfRequestComplete(req, completeSt);
    return TRUE;
}

static VOID BtDrainEventReads(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    /* Wait-free single-drainer handoff prevents DPC/PollTimer/ReadHci from ever
     * completing Event IRPs out of hardware FIFO order. */
    InterlockedExchange(&DevCtx->EventDrainRequested, 1);
    for (;;) {
        if (InterlockedCompareExchange(&DevCtx->EventDrainActive, 1, 0) != 0) {
            return;
        }
        InterlockedExchange(&DevCtx->EventDrainRequested, 0);
        while (BtTryCompleteOneEventRead(DevCtx)) {
        }
        InterlockedExchange(&DevCtx->EventDrainActive, 0);
        if (InterlockedCompareExchange(&DevCtx->EventDrainRequested, 0, 0) == 0) {
            return;
        }
    }
}

static BOOLEAN BtTryCompleteOneAclRead(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    WDFREQUEST req = WDF_NO_HANDLE;
    NTSTATUS completeSt = STATUS_SUCCESS;
    SIZE_T bytesOut = 0U;

    WdfSpinLockAcquire(DevCtx->IpcLock);
    if (!DevCtx->TransportReady || DevCtx->DeviceQuiesced || !DevCtx->BtIpc.initialized) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    uint16_t peekLen = 0U;
    if (!brcm_bt_peek_acl_len(&DevCtx->BtIpc, &peekLen)) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    NTSTATUS status = WdfIoQueueRetrieveNextRequest(DevCtx->PendingAclReadQueue, &req);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = NULL;
    SIZE_T outLen = 0U;
    status = BtRetrieveBthxOutputBuffer(req,
                                        sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
                                        (PVOID *)&outCtx,
                                        &outLen);
    if (!NT_SUCCESS(status) || outCtx == NULL) {
        completeSt = NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    } else {
        SIZE_T payloadCap = outLen - FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
        if (payloadCap < 4U || (SIZE_T)peekLen > payloadCap) {
            /* Keep ACL frame intact in acl_q; fail only the undersized IRP */
            completeSt = STATUS_BUFFER_TOO_SMALL;
        } else {
            uint16_t hflags = 0U;
            uint16_t aclLen = 0U;
            uint16_t aclCap = ((payloadCap - 4U) > 0xFFFFU) ? 0xFFFFU : (uint16_t)(payloadCap - 4U);
            brcm_status_t bst = brcm_bt_acl_rx(&DevCtx->BtIpc,
                                               &hflags,
                                               &outCtx->Data[4],
                                               aclCap,
                                               &aclLen);
            if (bst == BRCM_OK) {
                outCtx->Type    = HciPacketAclData;
                outCtx->DataLen = 4U + (ULONG)aclLen;
                brcm_put_le16(&outCtx->Data[0], hflags);
                brcm_put_le16(&outCtx->Data[2], aclLen);
                bytesOut   = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 4U + (SIZE_T)aclLen;
                completeSt = STATUS_SUCCESS;
            } else if (bst == BRCM_ERR_NO_SPACE) {
                completeSt = STATUS_BUFFER_TOO_SMALL;
            } else {
                WdfSpinLockRelease(DevCtx->IpcLock);
                status = WdfRequestRequeue(req);
                if (!NT_SUCCESS(status)) {
                    WdfRequestComplete(req, status);
                }
                return FALSE;
            }
        }
    }
    WdfSpinLockRelease(DevCtx->IpcLock);

    if (NT_SUCCESS(completeSt) && bytesOut > 0U) {
        LONG aclCount = InterlockedIncrement(&DevCtx->DiagBthxReadAcl);
        if (DevCtx->DiagRegistryEnabled) {
            InterlockedExchange(&DevCtx->BthxDiagDirty, 1);
            if (BtIsBthxTelemetryMilestone(aclCount)) {
                BtScheduleBthxDiagFlush(DevCtx);
            }
        }
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, bytesOut);
        return TRUE;
    }

    WdfRequestComplete(req, completeSt);
    return TRUE;
}

static VOID BtDrainAclReads(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    InterlockedExchange(&DevCtx->AclDrainRequested, 1);
    for (;;) {
        if (InterlockedCompareExchange(&DevCtx->AclDrainActive, 1, 0) != 0) {
            return;
        }
        InterlockedExchange(&DevCtx->AclDrainRequested, 0);
        while (BtTryCompleteOneAclRead(DevCtx)) {
        }
        InterlockedExchange(&DevCtx->AclDrainActive, 0);
        if (InterlockedCompareExchange(&DevCtx->AclDrainRequested, 0, 0) == 0) {
            return;
        }
    }
}

static BOOLEAN BtTryCompleteOneScoRead(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx->PendingScoReadQueue == WDF_NO_HANDLE) {
        return FALSE;
    }

    WDFREQUEST req = WDF_NO_HANDLE;
    NTSTATUS completeSt = STATUS_SUCCESS;
    SIZE_T bytesOut = 0U;

    WdfSpinLockAcquire(DevCtx->IpcLock);
    if (!DevCtx->TransportReady || DevCtx->DeviceQuiesced ||
        !DevCtx->BtIpc.initialized || !DevCtx->BtIpc.sco_enabled) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    uint16_t peekLen = 0U;
    if (!brcm_bt_peek_sco_len(&DevCtx->BtIpc, &peekLen)) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    NTSTATUS status = WdfIoQueueRetrieveNextRequest(DevCtx->PendingScoReadQueue, &req);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockRelease(DevCtx->IpcLock);
        return FALSE;
    }

    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = NULL;
    SIZE_T outLen = 0U;
    status = BtRetrieveBthxOutputBuffer(req,
                                        sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
                                        (PVOID *)&outCtx,
                                        &outLen);
    if (!NT_SUCCESS(status) || outCtx == NULL) {
        completeSt = NT_SUCCESS(status) ? STATUS_INVALID_PARAMETER : status;
    } else {
        SIZE_T payloadCap = outLen - FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
        if (payloadCap < 3U || (SIZE_T)peekLen > payloadCap) {
            completeSt = STATUS_BUFFER_TOO_SMALL;
        } else {
            uint16_t hflags = 0U;
            uint8_t  scoLen = 0U;
            uint8_t  scoCap = ((payloadCap - 3U) > 0xFFU) ? 0xFFU : (uint8_t)(payloadCap - 3U);
            brcm_status_t bst = brcm_bt_sco_rx(&DevCtx->BtIpc,
                                               &hflags,
                                               &outCtx->Data[3],
                                               scoCap,
                                               &scoLen);
            if (bst == BRCM_OK) {
                outCtx->Type    = (BTHX_HCI_PACKET_TYPE)APPLE_BT_HCI_PKT_SCO_DATA;
                outCtx->DataLen = 3U + (ULONG)scoLen;
                brcm_put_le16(&outCtx->Data[0], hflags);
                outCtx->Data[2] = scoLen;
                bytesOut   = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 3U + (SIZE_T)scoLen;
                completeSt = STATUS_SUCCESS;
            } else if (bst == BRCM_ERR_NO_SPACE) {
                completeSt = STATUS_BUFFER_TOO_SMALL;
            } else if (bst == BRCM_ERR_UNSUPPORTED) {
                completeSt = STATUS_NOT_SUPPORTED;
            } else {
                WdfSpinLockRelease(DevCtx->IpcLock);
                status = WdfRequestRequeue(req);
                if (!NT_SUCCESS(status)) {
                    WdfRequestComplete(req, status);
                }
                return FALSE;
            }
        }
    }
    WdfSpinLockRelease(DevCtx->IpcLock);

    if (NT_SUCCESS(completeSt) && bytesOut > 0U) {
        LONG scoCount = InterlockedIncrement(&DevCtx->DiagBthxReadSco);
        if (DevCtx->DiagRegistryEnabled) {
            InterlockedExchange(&DevCtx->BthxDiagDirty, 1);
            if (BtIsBthxTelemetryMilestone(scoCount)) {
                BtScheduleBthxDiagFlush(DevCtx);
            }
        }
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, bytesOut);
        return TRUE;
    }

    WdfRequestComplete(req, completeSt);
    return TRUE;
}

static VOID BtDrainScoReads(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    InterlockedExchange(&DevCtx->ScoDrainRequested, 1);
    for (;;) {
        if (InterlockedCompareExchange(&DevCtx->ScoDrainActive, 1, 0) != 0) {
            return;
        }
        InterlockedExchange(&DevCtx->ScoDrainRequested, 0);
        while (BtTryCompleteOneScoRead(DevCtx)) {
        }
        InterlockedExchange(&DevCtx->ScoDrainActive, 0);
        if (InterlockedCompareExchange(&DevCtx->ScoDrainRequested, 0, 0) == 0) {
            return;
        }
    }
}

static brcm_status_t BtSubmitHciWriteLocked(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ const BTHX_HCI_READ_WRITE_CONTEXT *InCtx,
    _Out_ PBOOLEAN OutIsCmdWrite,
    _Out_ uint16_t *OutCmdOpcode)
{
    *OutIsCmdWrite = FALSE;
    *OutCmdOpcode  = 0U;

    for (ULONG attempt = 0U; attempt < 2U; attempt++) {
        brcm_status_t bst = BRCM_ERR_UNSUPPORTED;
        if (InCtx->Type == HciPacketCommand && InCtx->DataLen >= 3U) {
            uint16_t opcode = brcm_get_le16(&InCtx->Data[0]);
            uint8_t  plen   = InCtx->Data[2];
            *OutIsCmdWrite = TRUE;
            *OutCmdOpcode  = opcode;
            if ((ULONG)(3U + (ULONG)plen) <= InCtx->DataLen) {
                bst = brcm_bt_send_hci_cmd(&DevCtx->BtIpc,
                                           opcode,
                                           (plen > 0U) ? &InCtx->Data[3] : NULL,
                                           plen);
            } else {
                bst = BRCM_ERR_INVALID_ARG;
            }
        } else if (InCtx->Type == HciPacketAclData && InCtx->DataLen >= 4U) {
            uint16_t hflags = brcm_get_le16(&InCtx->Data[0]);
            uint16_t plen   = brcm_get_le16(&InCtx->Data[2]);
            if ((ULONG)(4U + (ULONG)plen) <= InCtx->DataLen) {
                bst = brcm_bt_acl_tx(&DevCtx->BtIpc,
                                     hflags,
                                     (plen > 0U) ? &InCtx->Data[4] : NULL,
                                     plen);
            } else {
                bst = BRCM_ERR_INVALID_ARG;
            }
        } else if ((ULONG)InCtx->Type == APPLE_BT_HCI_PKT_SCO_DATA && InCtx->DataLen >= 3U) {
            uint16_t hflags = brcm_get_le16(&InCtx->Data[0]);
            uint8_t  plen   = InCtx->Data[2];
            if ((ULONG)(3U + (ULONG)plen) <= InCtx->DataLen) {
                bst = brcm_bt_sco_tx(&DevCtx->BtIpc,
                                     hflags,
                                     (plen > 0U) ? &InCtx->Data[3] : NULL,
                                     plen);
            } else {
                bst = BRCM_ERR_INVALID_ARG;
            }
        }

        if (bst == BRCM_ERR_RING_FULL && attempt == 0U) {
            /* Reclaim ACK completions immediately and retry once before queuing overflow */
            (void)brcm_bt_poll_completions(&DevCtx->BtIpc);
            continue;
        }
        return bst;
    }

    return BRCM_ERR_RING_FULL;
}

static VOID BtCompleteHciWriteRequest(
    _In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx,
    _In_ WDFREQUEST Request,
    _In_ brcm_status_t Bst,
    _In_ ULONG WrittenBytes,
    _In_ BOOLEAN IsCmdWrite,
    _In_ uint16_t CmdOpcode)
{
    NTSTATUS status = BtStatusToNtStatus(Bst);
    ULONG_PTR info = 0U;
    if (NT_SUCCESS(status)) {
        if (IsCmdWrite) {
            InterlockedExchange(&DevCtx->DiagLastWriteOpcode, (LONG)CmdOpcode);
        }
        LONG writeCnt = InterlockedIncrement(&DevCtx->DiagBthxWriteHci);
        if (DevCtx->DiagRegistryEnabled) {
            InterlockedExchange(&DevCtx->BthxDiagDirty, 1);
            if (BtIsBthxTelemetryMilestone(writeCnt)) {
                BtScheduleBthxDiagFlush(DevCtx);
            }
        }
        PULONG outBytes = NULL;
        SIZE_T outBufSz = 0U;
        if (NT_SUCCESS(BtRetrieveBthxOutputBuffer(Request,
                                                  sizeof(ULONG),
                                                  (PVOID *)&outBytes,
                                                  &outBufSz)) &&
            outBytes != NULL && outBufSz >= sizeof(ULONG)) {
            *outBytes = WrittenBytes;
            info = sizeof(ULONG);
        } else {
            info = WrittenBytes;
        }
    }
    WdfRequestCompleteWithInformation(Request, status, info);
}

static VOID BtDrainPendingWrites(_In_ PAPPLE_BT_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->PendingWriteQueue == WDF_NO_HANDLE) {
        return;
    }

    InterlockedExchange(&DevCtx->WriteDrainRequested, 1);
    for (;;) {
        if (InterlockedCompareExchange(&DevCtx->WriteDrainActive, 1, 0) != 0) {
            return;
        }
        InterlockedExchange(&DevCtx->WriteDrainRequested, 0);

        for (;;) {
            WDFREQUEST req = WDF_NO_HANDLE;
            NTSTATUS qSt = WdfIoQueueRetrieveNextRequest(DevCtx->PendingWriteQueue, &req);
            if (!NT_SUCCESS(qSt)) {
                break;
            }

            PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
            SIZE_T inLen = 0U;
            NTSTATUS bufSt = BtRetrieveBthxInputBuffer(req,
                                                       sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
                                                       (PVOID *)&inCtx,
                                                       &inLen);
            SIZE_T availData = (NT_SUCCESS(bufSt) && inCtx != NULL &&
                                inLen > FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data))
                                   ? (inLen - FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data))
                                   : 0U;
            if (!NT_SUCCESS(bufSt) || inCtx == NULL || inCtx->DataLen > availData) {
                WdfRequestComplete(req, NT_SUCCESS(bufSt) ? STATUS_INVALID_BUFFER_SIZE : bufSt);
                continue;
            }

            ULONG writtenBytes = inCtx->DataLen;
            BOOLEAN isCmdWrite = FALSE;
            uint16_t cmdOpcode = 0U;
            brcm_status_t bst = BRCM_ERR_NOT_READY;

            WdfSpinLockAcquire(DevCtx->IpcLock);
            if (DevCtx->TransportReady && !DevCtx->DeviceQuiesced &&
                DevCtx->BtIpc.initialized && DevCtx->RingsReady) {
                bst = BtSubmitHciWriteLocked(DevCtx, inCtx, &isCmdWrite, &cmdOpcode);
            }
            WdfSpinLockRelease(DevCtx->IpcLock);

            if (bst == BRCM_ERR_RING_FULL) {
                /* Requeue at head of PendingWriteQueue to preserve strict FIFO order */
                NTSTATUS rqSt = WdfRequestRequeue(req);
                if (!NT_SUCCESS(rqSt)) {
                    WdfRequestComplete(req, rqSt);
                }
                break;
            }

            BtCompleteHciWriteRequest(DevCtx, req, bst, writtenBytes, isCmdWrite, cmdOpcode);
        }

        InterlockedExchange(&DevCtx->WriteDrainActive, 0);
        if (InterlockedCompareExchange(&DevCtx->WriteDrainRequested, 0, 0) == 0) {
            return;
        }
    }
}

static VOID AppleBtDispatchBthxIoctl(
    _In_ PAPPLE_BT_DEVICE_CONTEXT devCtx,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);

    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    switch (IoControlCode) {
    case IOCTL_BTHX_GET_VERSION: {
        LONG getVerCnt = InterlockedIncrement(&devCtx->DiagBthxGetVer);
        if (getVerCnt <= 4 || BtIsBthxTelemetryMilestone(getVerCnt)) {
            BtScheduleBthxDiagFlush(devCtx);
        }
        if (!devCtx->TransportReady || !devCtx->FwStaged || !devCtx->RingsReady) {
            WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
            return;
        }
        PBTHX_VERSION ver = NULL;
        status = BtRetrieveBthxOutputBuffer(Request, sizeof(*ver), (PVOID *)&ver, NULL);
        if (NT_SUCCESS(status) && ver != NULL) {
            ver->Version = devCtx->BthxVersion.Version;
            info = sizeof(*ver);
        }
        WdfRequestCompleteWithInformation(Request, status, info);
        return;
    }

    case IOCTL_BTHX_SET_VERSION: {
        LONG setVerCnt = InterlockedIncrement(&devCtx->DiagBthxSetVer);
        if (setVerCnt <= 4 || BtIsBthxTelemetryMilestone(setVerCnt)) {
            BtScheduleBthxDiagFlush(devCtx);
        }
        if (!devCtx->TransportReady || !devCtx->FwStaged || !devCtx->RingsReady) {
            WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
            return;
        }
        PBTHX_VERSION ver = NULL;
        status = BtRetrieveBthxInputBuffer(Request, sizeof(*ver), (PVOID *)&ver, NULL);
        if (NT_SUCCESS(status) && ver != NULL) {
            devCtx->BthxVersion = *ver;
        }
        WdfRequestCompleteWithInformation(Request, status, 0);
        return;
    }

    case IOCTL_BTHX_QUERY_CAPABILITIES: {
        LONG capsCnt = InterlockedIncrement(&devCtx->DiagBthxQueryCaps);
        if (capsCnt <= 4 || BtIsBthxTelemetryMilestone(capsCnt)) {
            BtScheduleBthxDiagFlush(devCtx);
        }
        if (!devCtx->TransportReady || !devCtx->FwStaged || !devCtx->RingsReady) {
            WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
            return;
        }
        PBTHX_CAPABILITIES caps = NULL;
        status = BtRetrieveBthxOutputBuffer(Request, sizeof(*caps), (PVOID *)&caps, NULL);
        if (NT_SUCCESS(status) && caps != NULL) {
            /*
             * Windows 11 inbox bthmini.sys Fdo::EvtDevicePrepareHardware rejects the
             * BTHX transport with STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182)
             * unless MaxAclTransferInSize >= 259, ScoSupport == ScoSupportHCIBypass,
             * and MaxScoChannels == 1 (matching WDK serialhcibus/Fdo.c:480-482).
             */
            RtlZeroMemory(caps, sizeof(*caps));
            caps->MaxAclTransferInSize = BRCM_BT_ACL_MAX_PAYLOAD - 4U;
            caps->MaxScoChannels       = 1U;
            caps->ScoSupport           = ScoSupportHCIBypass;
            caps->IsDeviceIdleCapable  = FALSE;
            caps->IsDeviceWakeCapable  = devCtx->WakeCapableEnabled ? TRUE : FALSE;
            info = sizeof(*caps);
        }
        WdfRequestCompleteWithInformation(Request, status, info);
        return;
    }

    case IOCTL_BTHX_WRITE_HCI: {
        PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
        SIZE_T inLen = 0;
        status = BtRetrieveBthxInputBuffer(Request,
                                           sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
                                           (PVOID *)&inCtx,
                                           &inLen);
        if (!NT_SUCCESS(status) || inCtx == NULL ||
            !devCtx->TransportReady || !devCtx->FwStaged || !devCtx->RingsReady) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_DEVICE_NOT_READY : status);
            return;
        }

        SIZE_T availData = (inLen > FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data))
                               ? (inLen - FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data))
                               : 0U;
        if (inCtx->DataLen > availData) {
            WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
            return;
        }

        /* Drain any previously queued overflow writes first to preserve strict FIFO order */
        if (BtHasPendingWrites(devCtx)) {
            BtDrainPendingWrites(devCtx);
        }

        ULONG writtenBytes = inCtx->DataLen;
        brcm_status_t bst = BRCM_ERR_NOT_READY;
        BOOLEAN isCmdWrite = FALSE;
        uint16_t cmdOpcode = 0U;
        BOOLEAN queuedOverflow = FALSE;
        NTSTATUS fwdStatus = STATUS_SUCCESS;

        WdfSpinLockAcquire(devCtx->IpcLock);
        /* Re-verify TransportReady && !DeviceQuiesced && BtIpc.initialized INSIDE IpcLock
         * to prevent any WRITE_HCI vs AppleBtEvtD0Exit teardown race! */
        if (!devCtx->TransportReady || devCtx->DeviceQuiesced ||
            !devCtx->BtIpc.initialized || !devCtx->RingsReady) {
            bst = BRCM_ERR_NOT_READY;
        } else if (BtHasPendingWrites(devCtx)) {
            if (devCtx->PendingWriteQueue != WDF_NO_HANDLE) {
                fwdStatus = WdfRequestForwardToIoQueue(Request, devCtx->PendingWriteQueue);
                queuedOverflow = TRUE;
            } else {
                bst = BRCM_ERR_RING_FULL;
            }
        } else {
            bst = BtSubmitHciWriteLocked(devCtx, inCtx, &isCmdWrite, &cmdOpcode);
            if (bst == BRCM_ERR_RING_FULL && devCtx->PendingWriteQueue != WDF_NO_HANDLE) {
                fwdStatus = WdfRequestForwardToIoQueue(Request, devCtx->PendingWriteQueue);
                queuedOverflow = TRUE;
            }
        }
        WdfSpinLockRelease(devCtx->IpcLock);

        if (queuedOverflow) {
            if (NT_SUCCESS(fwdStatus)) {
                /* Immediate retry in case DPC drained ACKs right before forwarding */
                BtDrainPendingWrites(devCtx);
                return;
            }
            WdfRequestComplete(Request, fwdStatus);
            return;
        }

        BtCompleteHciWriteRequest(devCtx, Request, bst, writtenBytes, isCmdWrite, cmdOpcode);
        return;
    }

    case IOCTL_BTHX_READ_HCI: {
        if (!devCtx->TransportReady || !devCtx->FwStaged || !devCtx->RingsReady) {
            WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
            return;
        }
        BTHX_HCI_PACKET_TYPE pktType = HciPacketEvent;
        if (InputBufferLength >= sizeof(BTHX_HCI_PACKET_TYPE)) {
            BTHX_HCI_PACKET_TYPE *inType = NULL;
            status = BtRetrieveBthxInputBuffer(Request,
                                               sizeof(BTHX_HCI_PACKET_TYPE),
                                               (PVOID *)&inType,
                                               NULL);
            if (!NT_SUCCESS(status) || inType == NULL) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return;
            }
            pktType = *inType;
        }

        if (pktType == HciPacketEvent ||
            pktType == HciPacketAclData ||
            (ULONG)pktType == APPLE_BT_HCI_PKT_SCO_DATA) {
            LONG readCnt = InterlockedIncrement(&devCtx->DiagBthxReadHci);
            if (devCtx->DiagRegistryEnabled) {
                InterlockedExchange(&devCtx->BthxDiagDirty, 1);
                if (BtIsBthxTelemetryMilestone(readCnt)) {
                    BtScheduleBthxDiagFlush(devCtx);
                }
            }

            /* Immediately drain hardware completions & forward IRP INSIDE IpcLock so
             * AppleBtEvtD0Exit quiesce can never race with queuing a new read IRP. */
            BOOLEAN hasEvtPeer = FALSE;
            BOOLEAN hasAclPeer = FALSE;
            BOOLEAN hasScoPeer = FALSE;
            NTSTATUS fwdSt     = STATUS_DEVICE_NOT_READY;
            WdfSpinLockAcquire(devCtx->IpcLock);
            if (devCtx->TransportReady && !devCtx->DeviceQuiesced &&
                devCtx->BtIpc.initialized && devCtx->RingsReady) {
                (void)brcm_bt_poll_completions(&devCtx->BtIpc);
                hasEvtPeer = (devCtx->BtIpc.evt_q_count > 0U) ? TRUE : FALSE;
                hasAclPeer = (devCtx->BtIpc.acl_q_count > 0U) ? TRUE : FALSE;
                BOOLEAN scoReady = devCtx->BtIpc.sco_enabled ? TRUE : FALSE;
                hasScoPeer = (scoReady && devCtx->BtIpc.sco_q_count > 0U) ? TRUE : FALSE;

                if (pktType == HciPacketEvent) {
                    fwdSt = WdfRequestForwardToIoQueue(Request, devCtx->PendingEventReadQueue);
                } else if ((ULONG)pktType == APPLE_BT_HCI_PKT_SCO_DATA) {
                    if (!scoReady || devCtx->PendingScoReadQueue == WDF_NO_HANDLE) {
                        fwdSt = STATUS_NOT_SUPPORTED;
                    } else {
                        fwdSt = WdfRequestForwardToIoQueue(Request, devCtx->PendingScoReadQueue);
                    }
                } else {
                    fwdSt = WdfRequestForwardToIoQueue(Request, devCtx->PendingAclReadQueue);
                }
            }
            WdfSpinLockRelease(devCtx->IpcLock);

            if (!NT_SUCCESS(fwdSt)) {
                WdfRequestComplete(Request, fwdSt);
                return;
            }

            if (pktType == HciPacketEvent) {
                BtDrainEventReads(devCtx);
                if (hasAclPeer) {
                    BtDrainAclReads(devCtx);
                }
                if (hasScoPeer) {
                    BtDrainScoReads(devCtx);
                }
                return;
            }

            if ((ULONG)pktType == APPLE_BT_HCI_PKT_SCO_DATA) {
                BtDrainScoReads(devCtx);
                if (hasEvtPeer) {
                    BtDrainEventReads(devCtx);
                }
                if (hasAclPeer) {
                    BtDrainAclReads(devCtx);
                }
                return;
            }

            BtDrainAclReads(devCtx);
            if (hasEvtPeer) {
                BtDrainEventReads(devCtx);
            }
            if (hasScoPeer) {
                BtDrainScoReads(devCtx);
            }
            return;
        }

        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    default:
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
}

_Use_decl_annotations_
VOID AppleBtEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);
    AppleBtDispatchBthxIoctl(devCtx, Request, OutputBufferLength, InputBufferLength, IoControlCode);
}

_Use_decl_annotations_
VOID AppleBtEvtIoInternalDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);
    AppleBtDispatchBthxIoctl(devCtx, Request, OutputBufferLength, InputBufferLength, IoControlCode);
}

/* ==========================================================================
 * MSI Interrupt ISR & DPC
 * ========================================================================== */

_Use_decl_annotations_
BOOLEAN AppleBtEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);

    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);
    InterlockedIncrement(&devCtx->MsiCount);

    /*
     * BCM4378/4387/4388 uses a dedicated edge-triggered MSI vector (Linux
     * hci_bcm4377.c: MSIs are auto-acked; bootstage/RTI transitions also fire
     * this MSI). Never mutate Converged IPC ring fields at DIRQL without
     * IpcLock — simply claim the dedicated MSI and defer all completion ring
     * draining to the DPC under IpcLock.
     */
    if (!devCtx->TransportReady || !devCtx->FwStaged) {
        return TRUE;
    }

    if (devCtx->DiagRegistryEnabled) {
        InterlockedExchange(&devCtx->BthxDiagDirty, 1);
    }
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

_Use_decl_annotations_
VOID AppleBtEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(AssociatedObject);

    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);

    if (!devCtx->TransportReady || devCtx->DeviceQuiesced || !devCtx->BtIpc.initialized) {
        return;
    }

    /* Poll all Converged IPC completion rings (ACK + EVENT) and advance PatchRAM if active */
    WdfSpinLockAcquire(devCtx->IpcLock);
    if (devCtx->TransportReady && !devCtx->DeviceQuiesced && devCtx->BtIpc.initialized) {
        (void)brcm_bt_poll_completions(&devCtx->BtIpc);
        while (devCtx->BtIpc.state == BRCM_BT_STATE_MINIDRV_SENT ||
               devCtx->BtIpc.state == BRCM_BT_STATE_PATCHRAM_XFER ||
               devCtx->BtIpc.state == BRCM_BT_STATE_LAUNCH_SENT) {
            brcm_hci_event_t evt;
            if (brcm_bt_process_event(&devCtx->BtIpc, &evt) != BRCM_OK) {
                break;
            }
            BtSnoopHciEventLocked(devCtx, &evt);
            if (devCtx->BtIpc.state == BRCM_BT_STATE_READY) {
                devCtx->PatchRamLoaded = TRUE;
                break;
            }
        }
    }
    WdfSpinLockRelease(devCtx->IpcLock);

    /* Drain any queued overflow HCI/ACL/SCO write IRPs now that ACK slots freed up */
    if (BtHasPendingWrites(devCtx)) {
        BtDrainPendingWrites(devCtx);
    }

    /* Serialized per-channel RX delivery prevents out-of-order IRP completion races */
    BtDrainEventReads(devCtx);
    BtDrainAclReads(devCtx);
    BtDrainScoReads(devCtx);
}

/*
 * Lightweight periodic polling fallback (DISPATCH_LEVEL) for Converged IPC
 * completion rings and opt-in (EnableDiagRegistry=1) telemetry flushes.
 * Uses a lock-free head!=tail check first so idle ticks cost zero spinlocks
 * and zero MMIO, while still draining ACK_HCI_ACL / EVENT_HCI_ACL even when
 * pendingEvt == 0 && pendingAcl == 0 (transient read gaps or H2D TX bursts).
 */
_Use_decl_annotations_
VOID AppleBtEvtPollTimer(WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    if (device == WDF_NO_HANDLE) {
        return;
    }

    PAPPLE_BT_DEVICE_CONTEXT devCtx = AppleBtGetDeviceContext(device);
    if (!devCtx->TransportReady || !devCtx->FwStaged || !devCtx->RingsReady ||
        devCtx->DeviceQuiesced || !devCtx->BtIpc.initialized) {
        return;
    }

    /* Opt-in (EnableDiagRegistry=1) dirty-gated periodic (~1 s) telemetry flush */
    if (devCtx->DiagRegistryEnabled &&
        devCtx->BthxDiagWorkItem != WDF_NO_HANDLE &&
        InterlockedCompareExchange(&devCtx->BthxDiagDirty, 0, 0) != 0) {
        LONG64 nowTicks  = (LONG64)KeQueryInterruptTime();
        LONG64 prevTicks = InterlockedCompareExchange64(&devCtx->LastDiagFlushTicks, 0, 0);
        if (prevTicks == 0 || (nowTicks - prevTicks) >= 10000000LL) {
            if (InterlockedCompareExchange64(&devCtx->LastDiagFlushTicks,
                                             nowTicks,
                                             prevTicks) == prevTicks) {
                WdfWorkItemEnqueue(devCtx->BthxDiagWorkItem);
            }
        }
    }

    BOOLEAN hasPendingWrites = BtHasPendingWrites(devCtx);
    if (!brcm_bt_has_pending_completions(&devCtx->BtIpc) && !hasPendingWrites) {
        return;
    }

    uint32_t drained = 0U;
    BOOLEAN hasQueued = FALSE;
    WdfSpinLockAcquire(devCtx->IpcLock);
    if (devCtx->TransportReady && !devCtx->DeviceQuiesced && devCtx->BtIpc.initialized) {
        drained = brcm_bt_poll_completions(&devCtx->BtIpc);
        hasQueued = (devCtx->BtIpc.evt_q_count > 0U ||
                     devCtx->BtIpc.acl_q_count > 0U ||
                     (devCtx->BtIpc.sco_enabled && devCtx->BtIpc.sco_q_count > 0U))
                        ? TRUE
                        : FALSE;
    }
    WdfSpinLockRelease(devCtx->IpcLock);

    if (hasPendingWrites || drained > 0U) {
        if (BtHasPendingWrites(devCtx)) {
            BtDrainPendingWrites(devCtx);
        }
    }

    if (drained > 0U || hasQueued) {
        BtDrainEventReads(devCtx);
        BtDrainAclReads(devCtx);
        BtDrainScoReads(devCtx);
    }
}

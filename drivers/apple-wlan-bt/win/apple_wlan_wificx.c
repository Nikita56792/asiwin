/* SPDX-License-Identifier: MIT */
/*
 * apple_wlan_wificx.c - Windows 11 ARM64 WiFiCx + NetAdapterCx PCIe driver
 *                       glue for Apple Silicon Broadcom BCM4387 / BCM4388 /
 *                       BCM4378 WLAN endpoints.
 */

#include "apple_wlan_wificx.h"
#include "apple_bt_pcie.h"

/* ==========================================================================
 * Global WinPE Diagnostic Control Device State (\\.\AppleWlanDiag)
 * ========================================================================== */

static WDFWAITLOCK                g_WlanDiagLock = WDF_NO_HANDLE;
static WDFDEVICE                  g_WlanDiagDevice = WDF_NO_HANDLE;
static PAPPLE_WLAN_DEVICE_CONTEXT g_ActiveWlanDevCtx = NULL;
static volatile LONG              g_AppleWlanBtStartedDevices = 0;
static BOOLEAN                    g_WlanOwnsBtDiag = FALSE;

static NTSTATUS BrcmStatusToNtStatus(brcm_status_t st);
static VOID WlanEnsureTxFlowRingLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanTeardownTxFlowRingLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanTeardownTxFlowRingSyncPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ ULONG MaxWaitMs);
static VOID WlanReapTxCompletionsLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static const brcm_bss_entry_t *WlanFindCachedBssLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_opt_(6) const UCHAR *Bssid,
    _In_reads_opt_(SsidLen) const UCHAR *Ssid,
    _In_ UINT8 SsidLen);

#define APPLE_WLAN_IND_BSS_LIST            (1UL << 0)
#define APPLE_WLAN_IND_SCAN_COMPLETE       (1UL << 1)
#define APPLE_WLAN_IND_ASSOC_RESULT        (1UL << 2)
#define APPLE_WLAN_IND_CONNECT_COMPLETE    (1UL << 3)
#define APPLE_WLAN_IND_LINK_STATE          (1UL << 4)
#define APPLE_WLAN_IND_DISASSOC            (1UL << 5)
#define APPLE_WLAN_IND_DISCONNECT_COMPLETE (1UL << 6)

static VOID WlanFlushPendingWdiIndications(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanAbortPendingWdiTasksLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ NDIS_STATUS AbortStatus);
static VOID WlanAbortPendingWdiTasks(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ NDIS_STATUS AbortStatus);
static VOID WlanNotifyAllTxQueues(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanKickWorkItem(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static BOOLEAN WlanDetectFwTrapLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanRecoverFromFwTrapPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanSetConnectStepName(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_z_ const char *StepName);
static VOID WlanPublishTrapConsoleSnapshot(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanEnsurePciCommandEnabled(_In_ PAPPLE_WLAN_DEVICE_CONTEXT devCtx);
static NTSTATUS WlanBringUpFirmwareAndRx(_In_ PAPPLE_WLAN_DEVICE_CONTEXT devCtx);
static VOID WlanDiagQueryMacIfNeeded(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static EVT_WDF_INTERRUPT_SYNCHRONIZE AppleWlanEvtRearmMsiSync;
static EVT_WDF_INTERRUPT_SYNCHRONIZE AppleWlanEvtAckAndRearmMsiSync;
static VOID WlanSetFwReadySerialized(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN Ready,
    _In_ BOOLEAN SetRadioOn);
static VOID WlanInvalidateBar0WindowsSerialized(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanAckAndRearmMsiSerialized(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static UINT32 WlanRetryPendingRepostsLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN CommitAndBell);
static VOID WlanApplyPowerSaveModeSync(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT32 PmMode);
static VOID WlanHandleS0ixColdFallbackPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN CanFlushWorkItem);
static VOID WlanPublishDiagRegistryEx(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ForceFlush);
static BOOLEAN WlanEnqueueSimpleWorkLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ APPLE_WLAN_WORK_KIND Kind,
    _In_ UINT16 MsgId,
    _In_ UINT16 PortId,
    _In_ UINT32 TransactionId,
    _In_ BOOLEAN FlagValue,
    _In_reads_opt_(6) const UCHAR *PeerBssid);
static VOID WlanEmitLinkStateChangePassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT16 PortId,
    _In_ BOOLEAN LinkUp,
    _In_reads_(6) const UCHAR Bssid[6],
    _In_ UINT8 Channel,
    _In_ INT16 Rssi);
static VOID WlanEmitAssocResultPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT16 PortId,
    _In_reads_(6) const UCHAR Bssid[6],
    _In_reads_opt_(SsidLen) const UCHAR *Ssid,
    _In_ UINT8 SsidLen,
    _In_ UINT32 AuthAlgo,
    _In_ UINT32 CipherAlgo,
    _In_ UINT32 AssocStatus,
    _In_ UINT8 Channel);
static VOID WlanAddWifiPeerPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_(6) const UCHAR PeerMac[6]);
static VOID WlanRemoveWifiPeerPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);
static VOID WlanSetAdapterMediaStatePassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN Connected,
    _In_ UINT64 LinkSpeedBps);
static VOID WlanSendWdiIndication(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT16 MsgId,
    _In_ UINT16 PortId,
    _In_ UINT32 TransactionId,
    _In_ NDIS_STATUS WdiStatus,
    _In_reads_bytes_opt_(TlvLen) const uint8_t *TlvBuf,
    _In_ SIZE_T TlvLen);
static VOID WlanPublishDiagRegistry(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx);

static BOOLEAN WlanDiagHasNonZeroMac(_In_reads_(6) const UCHAR Mac[6])
{
    for (ULONG i = 0; i < 6U; i++) {
        if (Mac[i] != 0U) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN WlanDiagIsValidUnicastMac(_In_reads_(6) const UCHAR Mac[6])
{
    if (!WlanDiagHasNonZeroMac(Mac)) {
        return FALSE;
    }
    /* Reject multicast / broadcast addresses (bit 0 of octet 0 set, e.g. FF:FF:FF:FF:FF:FF) */
    if ((Mac[0] & 0x01U) != 0U) {
        return FALSE;
    }
    return TRUE;
}

static VOID WlanDiagSleepMs(_In_ ULONG Milliseconds)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER delay;
        delay.QuadPart = -10000LL * (LONGLONG)Milliseconds;
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    } else {
        KeStallExecutionProcessor((Milliseconds > 50U ? 50U : Milliseconds) * 1000U);
    }
}

static uint32_t WlanDiagParseSecurityFlags(_In_ const brcm_bss_entry_t *Entry)
{
    uint32_t flags = 0U;
    if ((Entry->capability & 0x0010U) != 0U) {
        flags |= APPLE_WLAN_DIAG_SEC_PRIVACY;
    }

    size_t ieLen = Entry->ie_len;
    if (ieLen > sizeof(Entry->ie_data)) {
        ieLen = sizeof(Entry->ie_data);
    }

    size_t pos = 0U;
    while (ieLen >= 2U && pos <= (ieLen - 2U)) {
        uint8_t id  = Entry->ie_data[pos];
        uint8_t len = Entry->ie_data[pos + 1U];
        if ((size_t)len > (ieLen - pos - 2U)) {
            break;
        }
        const uint8_t *body = &Entry->ie_data[pos + 2U];

        if (id == 48U) {
            /* IEEE 802.11 RSN IE (WPA2 / WPA3) */
            flags |= APPLE_WLAN_DIAG_SEC_WPA2;
            /* Version (2) + Group Cipher (4) + Pairwise Count (2) */
            if (len >= 8U) {
                uint16_t pwCount = brcm_get_le16(body + 6U);
                size_t akmOff = 8U + ((size_t)pwCount * 4U);
                if (akmOff + 2U <= (size_t)len) {
                    uint16_t akmCount = brcm_get_le16(body + akmOff);
                    size_t suitePos = akmOff + 2U;
                    for (uint16_t k = 0U; k < akmCount && (suitePos + 4U) <= (size_t)len; k++) {
                        if (body[suitePos] == 0x00U &&
                            body[suitePos + 1U] == 0x0FU &&
                            body[suitePos + 2U] == 0xACU &&
                            (body[suitePos + 3U] == 0x08U || body[suitePos + 3U] == 0x18U)) {
                            flags |= APPLE_WLAN_DIAG_SEC_WPA3_SAE;
                        }
                        suitePos += 4U;
                    }
                }
            }
        } else if (id == 221U && len >= 4U) {
            /* WPA1 Vendor Specific IE: OUI 00:50:F2, Type 0x01 */
            if (body[0] == 0x00U && body[1] == 0x50U &&
                body[2] == 0xF2U && body[3] == 0x01U) {
                flags |= APPLE_WLAN_DIAG_SEC_WPA;
            }
        }

        pos += 2U + (size_t)len;
    }

    return flags;
}

static BOOLEAN WlanIngestWlEventLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_bytes_(RawLen) const uint8_t *RxPtr,
    _In_ SIZE_T RawLen,
    _Out_opt_ PBOOLEAN OutIndicateBssList);

static VOID WlanDrainControlCompletionsLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ uint16_t TargetTransId,
    _Out_opt_ PBOOLEAN OutMatchedTarget)
{
    if (OutMatchedTarget != NULL) {
        *OutMatchedTarget = FALSE;
    }
    if (!DevCtx->MsgBuf.initialized) {
        return;
    }

    (void)brcm_msgbuf_repost_pending_ctrl_bufs(&DevCtx->MsgBuf);

    brcm_ioctl_result_t ioctlRes;
    for (ULONG iter = 0; iter < 64U; iter++) {
        brcm_ctrl_cmplt_kind_t kind = BRCM_CTRL_CMPLT_NONE;
        size_t evtLen = 0U;
        brcm_status_t st = brcm_msgbuf_ctrl_poll(&DevCtx->MsgBuf,
                                                 &kind,
                                                 &ioctlRes,
                                                 DevCtx->SyncIoctlRespTmp,
                                                 sizeof(DevCtx->SyncIoctlRespTmp),
                                                 DevCtx->EventScratch,
                                                 sizeof(DevCtx->EventScratch),
                                                 &evtLen);
        if (st == BRCM_ERR_MISMATCH) {
            /* Late completion for an already-cancelled IOCTL: IOCTLRESP buffer was
             * already reposted inside brcm_msgbuf_ctrl_poll; continue draining! */
            continue;
        }
        if (st != BRCM_OK) {
            break;
        }
        if (kind == BRCM_CTRL_CMPLT_IOCTL) {
            /* Match active PASSIVE_LEVEL synchronous 1-at-a-time IOCTL */
            if (DevCtx->SyncIoctlTransId != 0U && ioctlRes.trans_id == DevCtx->SyncIoctlTransId) {
                DevCtx->SyncIoctlStatus = ioctlRes.status;
                uint16_t copyLen = (ioctlRes.resp_len > sizeof(DevCtx->SyncIoctlRespBuf))
                                       ? (uint16_t)sizeof(DevCtx->SyncIoctlRespBuf)
                                       : (uint16_t)ioctlRes.resp_len;
                DevCtx->SyncIoctlRespLen = copyLen;
                if (copyLen > 0U) {
                    RtlCopyMemory(DevCtx->SyncIoctlRespBuf, DevCtx->SyncIoctlRespTmp, copyLen);
                }
                DevCtx->SyncIoctlDone = TRUE;
                (void)KeSetEvent(&DevCtx->IoctlCompleteEvent, IO_NO_INCREMENT, FALSE);
            }

            /* Real BCM4387 firmware returns resp_len == output_buf_len (e.g. 20B) for
             * cur_etheraddr with the 6-byte permanent MAC at offset 0 — match by trans_id
             * and accept any resp_len >= 6U rather than requiring resp_len == 6U! */
            BOOLEAN isMacResp = FALSE;
            if (DevCtx->MacIoctlTransId != 0U && ioctlRes.trans_id == DevCtx->MacIoctlTransId) {
                DevCtx->MacIoctlTransId = 0U;
                isMacResp = TRUE;
            } else if (DevCtx->MacIoctlTransId == 0U && ioctlRes.resp_len == 6U) {
                isMacResp = TRUE;
            }
            if (isMacResp && ioctlRes.status == 0 && ioctlRes.resp_len >= 6U &&
                WlanDiagIsValidUnicastMac(DevCtx->SyncIoctlRespTmp)) {
                RtlCopyMemory(DevCtx->MacAddress, DevCtx->SyncIoctlRespTmp, 6U);
            }

            if (DevCtx->DiagScanIoctlTransId != 0U &&
                ioctlRes.trans_id == DevCtx->DiagScanIoctlTransId) {
                DevCtx->DiagScanIoctlDone   = TRUE;
                DevCtx->DiagScanIoctlStatus = ioctlRes.status;
            }

            if (TargetTransId != 0U && ioctlRes.trans_id == TargetTransId &&
                OutMatchedTarget != NULL) {
                *OutMatchedTarget = TRUE;
            }
        } else if (kind == BRCM_CTRL_CMPLT_EVENT && evtLen >= 72U) {
            (void)WlanIngestWlEventLocked(DevCtx, DevCtx->EventScratch, evtLen, NULL);
        }
    }

    if (DevCtx->ActiveTxFlowId != 0U &&
        brcm_msgbuf_flowring_is_created(&DevCtx->MsgBuf, DevCtx->ActiveTxFlowId)) {
        (void)KeSetEvent(&DevCtx->FlowRingEvent, IO_NO_INCREMENT, FALSE);
    }
    if (DevCtx->DeletingTxFlowId != 0U &&
        !brcm_msgbuf_flowring_is_delete_pending(&DevCtx->MsgBuf, DevCtx->DeletingTxFlowId)) {
        DevCtx->DeletingTxFlowId = 0U;
        WlanReapTxCompletionsLocked(DevCtx);
        /* Firmware ACKed FLOW_RING_DELETE_C (0x06): safe to reclaim any remaining
         * in-flight TX bounce slots when no replacement FlowRing is active. */
        if (DevCtx->ActiveTxFlowId == 0U) {
            for (UINT32 s = 0U; s < APPLE_WLAN_TX_POOL_COUNT; s++) {
                if (DevCtx->TxSlotBusy[s]) {
                    PAPPLE_WLAN_QUEUE_CONTEXT owner = DevCtx->TxSlotOwner[s];
                    DevCtx->TxSlotBusy[s]  = FALSE;
                    DevCtx->TxSlotOwner[s] = NULL;
                    if (owner != NULL) {
                        owner->ReadyToComplete++;
                    }
                }
            }
        }
        (void)KeSetEvent(&DevCtx->FlowRingEvent, IO_NO_INCREMENT, FALSE);
    }
}

static VOID WlanFormatMacAscii(
    _In_reads_(6) const UCHAR Mac[6],
    _Out_writes_(18) char OutBuf[18])
{
    static const char kHex[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    size_t p = 0U;
    for (size_t i = 0U; i < 6U; i++) {
        OutBuf[p++] = kHex[(Mac[i] >> 4) & 0x0FU];
        OutBuf[p++] = kHex[Mac[i] & 0x0FU];
        if (i < 5U) {
            OutBuf[p++] = ':';
        }
    }
    OutBuf[p] = '\0';
}

static VOID WlanFormatSecurityIesHex(
    _In_reads_opt_(IeLen) const UCHAR *Ies,
    _In_ size_t IeLen,
    _Out_writes_(OutCap) char *OutHex,
    _In_ size_t OutCap)
{
    static const char kHex[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    if (OutHex == NULL || OutCap == 0U) {
        return;
    }
    OutHex[0] = '\0';
    if (Ies == NULL || IeLen < 2U) {
        return;
    }
    size_t dst = 0U;
    size_t pos = 0U;
    BOOLEAN first = TRUE;
    while (pos < IeLen && (IeLen - pos) >= 2U) {
        size_t pos1 = pos + 1U;
        if (pos1 >= IeLen) {
            break;
        }
        UCHAR id  = Ies[pos];
        UCHAR len = Ies[pos1];
        if ((size_t)len > (IeLen - pos - 2U)) {
            break;
        }
        size_t total = 2U + (size_t)len;
        BOOLEAN isRsn   = (id == 48U) ? TRUE : FALSE;
        BOOLEAN isRsnxe = (id == 244U) ? TRUE : FALSE;
        BOOLEAN isMdie  = (id == 54U) ? TRUE : FALSE;
        BOOLEAN isWpa   = (id == 221U && len >= 4U && (IeLen - pos) >= 6U &&
                           Ies[pos + 2U] == 0x00U && Ies[pos + 3U] == 0x50U &&
                           Ies[pos + 4U] == 0xF2U && Ies[pos + 5U] == 0x01U)
                              ? TRUE
                              : FALSE;
        BOOLEAN isWfa   = (id == 221U && len >= 4U && (IeLen - pos) >= 5U &&
                           Ies[pos + 2U] == 0x50U && Ies[pos + 3U] == 0x6FU &&
                           Ies[pos + 4U] == 0x9AU)
                              ? TRUE
                              : FALSE;
        if (isRsn || isRsnxe || isMdie || isWpa || isWfa) {
            if (!first && dst + 1U < OutCap) {
                OutHex[dst++] = '/';
            }
            first = FALSE;
            for (size_t k = 0U; k < total && (dst + 2U) < OutCap; k++) {
                UCHAR b = Ies[pos + k];
                OutHex[dst++] = kHex[(b >> 4) & 0x0FU];
                OutHex[dst++] = kHex[b & 0x0FU];
            }
        }
        pos += total;
    }
    OutHex[dst] = '\0';
}

static VOID WlanFormatBytesHex(
    _In_reads_opt_(Len) const UCHAR *Data,
    _In_ size_t Len,
    _Out_writes_(OutCap) char *OutHex,
    _In_ size_t OutCap)
{
    static const char kHex[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    if (OutHex == NULL || OutCap == 0U) {
        return;
    }
    OutHex[0] = '\0';
    if (Data == NULL || Len == 0U) {
        return;
    }
    size_t dst = 0U;
    for (size_t i = 0U; i < Len && (dst + 2U) < OutCap; i++) {
        UCHAR b = Data[i];
        OutHex[dst++] = kHex[(b >> 4) & 0x0FU];
        OutHex[dst++] = kHex[b & 0x0FU];
    }
    OutHex[dst] = '\0';
}

static VOID WlanFormatIeTagSummary(
    _In_reads_opt_(IeLen) const UCHAR *Ies,
    _In_ size_t IeLen,
    _Out_writes_(OutCap) char *OutBuf,
    _In_ size_t OutCap)
{
    static const char kHex[16] = {
        '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'
    };
    if (OutBuf == NULL || OutCap == 0U) {
        return;
    }
    OutBuf[0] = '\0';
    if (Ies == NULL || IeLen < 2U) {
        return;
    }
    size_t dst = 0U;
    size_t pos = 0U;
    while (pos + 2U <= IeLen) {
        UCHAR id  = Ies[pos];
        UCHAR len = Ies[pos + 1U];
        if ((size_t)len > (IeLen - pos - 2U)) {
            if (dst + 4U < OutCap) {
                OutBuf[dst++] = '!';
                OutBuf[dst++] = 'T';
                OutBuf[dst++] = 'R';
            }
            break;
        }
        if (dst > 0U && dst + 1U < OutCap) {
            OutBuf[dst++] = ',';
        }
        if (dst + 5U >= OutCap) {
            break;
        }
        OutBuf[dst++] = kHex[(id >> 4) & 0x0FU];
        OutBuf[dst++] = kHex[id & 0x0FU];
        OutBuf[dst++] = ':';
        OutBuf[dst++] = kHex[(len >> 4) & 0x0FU];
        OutBuf[dst++] = kHex[len & 0x0FU];
        pos += 2U + (size_t)len;
    }
    OutBuf[dst] = '\0';
}

static VOID WlanEnsureBssCachePrevPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->BssCachePrev != NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    brcm_bss_cache_t *prev = (brcm_bss_cache_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                                 sizeof(brcm_bss_cache_t),
                                                                 APPLE_WLAN_POOL_TAG);
    if (prev != NULL) {
        RtlZeroMemory(prev, sizeof(*prev));
        WdfSpinLockAcquire(DevCtx->HwLock);
        if (DevCtx->BssCachePrev == NULL) {
            DevCtx->BssCachePrev  = prev;
            DevCtx->BssPrevCursor = 0U;
            prev                  = NULL;
        }
        WdfSpinLockRelease(DevCtx->HwLock);
        if (prev != NULL) {
            ExFreePoolWithTag(prev, APPLE_WLAN_POOL_TAG);
        }
    }
}

static VOID WlanMergeBssCacheIntoPrevLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->BssCachePrev == NULL || DevCtx->BssCache.count == 0U) {
        return;
    }
    brcm_bss_cache_t *prev = DevCtx->BssCachePrev;
    uint32_t srcLimit = (DevCtx->BssCache.count < BRCM_MAX_SCAN_BSSS)
                            ? DevCtx->BssCache.count
                            : BRCM_MAX_SCAN_BSSS;
    for (uint32_t i = 0U; i < srcLimit; i++) {
        const brcm_bss_entry_t *src = &DevCtx->BssCache.entries[i];
        if (!src->valid) {
            continue;
        }
        uint32_t dstLimit = (prev->count < BRCM_MAX_SCAN_BSSS) ? prev->count : BRCM_MAX_SCAN_BSSS;
        uint32_t slot = BRCM_MAX_SCAN_BSSS;
        for (uint32_t k = 0U; k < dstLimit; k++) {
            if (prev->entries[k].valid &&
                RtlCompareMemory(prev->entries[k].bssid, src->bssid, 6U) == 6U) {
                slot = k;
                break;
            }
        }
        if (slot == BRCM_MAX_SCAN_BSSS) {
            if (prev->count < BRCM_MAX_SCAN_BSSS) {
                slot = prev->count++;
            } else {
                slot = DevCtx->BssPrevCursor % BRCM_MAX_SCAN_BSSS;
                DevCtx->BssPrevCursor = (slot + 1U) % BRCM_MAX_SCAN_BSSS;
            }
        }
        prev->entries[slot] = *src;
    }
}

static const brcm_bss_entry_t *WlanFindCachedBssExLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_opt_(6) const UCHAR *Bssid,
    _In_reads_opt_(SsidLen) const UCHAR *Ssid,
    _In_ UINT8 SsidLen,
    _Out_opt_ PBOOLEAN OutExactBssid,
    _Out_opt_ PBOOLEAN OutFromPrev)
{
    if (OutExactBssid != NULL) {
        *OutExactBssid = FALSE;
    }
    if (OutFromPrev != NULL) {
        *OutFromPrev = FALSE;
    }
    if (DevCtx == NULL) {
        return NULL;
    }

    uint32_t limit = (DevCtx->BssCache.count < BRCM_MAX_SCAN_BSSS)
                         ? DevCtx->BssCache.count
                         : BRCM_MAX_SCAN_BSSS;

    /* 1. Exact BSSID match in active scan cache */
    if (Bssid != NULL && WlanDiagIsValidUnicastMac(Bssid)) {
        for (uint32_t i = 0U; i < limit; i++) {
            const brcm_bss_entry_t *e = &DevCtx->BssCache.entries[i];
            if (e->valid && RtlCompareMemory(e->bssid, Bssid, 6U) == 6U) {
                if (OutExactBssid != NULL) {
                    *OutExactBssid = TRUE;
                }
                return e;
            }
        }
        /* 2. Exact BSSID match in persistent cross-scan cache (survives partial scans) */
        if (DevCtx->BssCachePrev != NULL) {
            uint32_t pLimit = (DevCtx->BssCachePrev->count < BRCM_MAX_SCAN_BSSS)
                                  ? DevCtx->BssCachePrev->count
                                  : BRCM_MAX_SCAN_BSSS;
            for (uint32_t i = 0U; i < pLimit; i++) {
                const brcm_bss_entry_t *e = &DevCtx->BssCachePrev->entries[i];
                if (e->valid && RtlCompareMemory(e->bssid, Bssid, 6U) == 6U) {
                    if (OutExactBssid != NULL) {
                        *OutExactBssid = TRUE;
                    }
                    if (OutFromPrev != NULL) {
                        *OutFromPrev = TRUE;
                    }
                    return e;
                }
            }
        }
    }

    /* 3. Strongest RSSI entry matching SSID in active scan cache */
    if (Ssid != NULL && SsidLen > 0U && SsidLen <= BRCM_MSGBUF_MAX_SSID_LEN) {
        const brcm_bss_entry_t *best = NULL;
        for (uint32_t i = 0U; i < limit; i++) {
            const brcm_bss_entry_t *e = &DevCtx->BssCache.entries[i];
            if (e->valid && e->ssid_len == SsidLen &&
                RtlCompareMemory(e->ssid, Ssid, SsidLen) == SsidLen) {
                if (best == NULL || e->rssi > best->rssi) {
                    best = e;
                }
            }
        }
        if (best != NULL) {
            return best;
        }
        /* 4. Strongest RSSI entry matching SSID in persistent cross-scan cache */
        if (DevCtx->BssCachePrev != NULL) {
            uint32_t pLimit = (DevCtx->BssCachePrev->count < BRCM_MAX_SCAN_BSSS)
                                  ? DevCtx->BssCachePrev->count
                                  : BRCM_MAX_SCAN_BSSS;
            for (uint32_t i = 0U; i < pLimit; i++) {
                const brcm_bss_entry_t *e = &DevCtx->BssCachePrev->entries[i];
                if (e->valid && e->ssid_len == SsidLen &&
                    RtlCompareMemory(e->ssid, Ssid, SsidLen) == SsidLen) {
                    if (best == NULL || e->rssi > best->rssi) {
                        best = e;
                    }
                }
            }
            if (best != NULL && OutFromPrev != NULL) {
                *OutFromPrev = TRUE;
            }
            return best;
        }
    }

    return NULL;
}

static const brcm_bss_entry_t *WlanFindCachedBssLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_opt_(6) const UCHAR *Bssid,
    _In_reads_opt_(SsidLen) const UCHAR *Ssid,
    _In_ UINT8 SsidLen)
{
    return WlanFindCachedBssExLocked(DevCtx, Bssid, Ssid, SsidLen, NULL, NULL);
}

static VOID WlanEnsureTxFlowRingLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || !DevCtx->FwReady || !DevCtx->MsgBuf.initialized ||
        DevCtx->DeviceQuiesced || DevCtx->ActiveTxFlowId != 0U) {
        return;
    }

    UCHAR da[6];
    if (WlanDiagHasNonZeroMac(DevCtx->ConnectedBssid)) {
        RtlCopyMemory(da, DevCtx->ConnectedBssid, 6U);
    } else {
        RtlFillMemory(da, 6U, 0xFFU);
    }

    UCHAR sa[6];
    if (WlanDiagHasNonZeroMac(DevCtx->MacAddress)) {
        RtlCopyMemory(sa, DevCtx->MacAddress, 6U);
    } else {
        sa[0] = 0x02U; sa[1] = 0xA4U; sa[2] = 0x83U;
        sa[3] = 0x43U; sa[4] = 0x87U; sa[5] = 0x01U;
    }

    uint16_t flowId = 0U;
    if (brcm_msgbuf_flowring_create(&DevCtx->MsgBuf,
                                    &DevCtx->DmaPool,
                                    0U,
                                    da,
                                    sa,
                                    0U,
                                    256U,
                                    &flowId) == BRCM_OK) {
        DevCtx->ActiveTxFlowId = flowId;
    }
}

static VOID WlanTeardownTxFlowRingLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->ActiveTxFlowId == 0U) {
        return;
    }
    uint16_t flowId = DevCtx->ActiveTxFlowId;
    DevCtx->ActiveTxFlowId = 0U;
    if (DevCtx->MsgBuf.initialized && !DevCtx->DeviceQuiesced) {
        if (brcm_msgbuf_flowring_delete(&DevCtx->MsgBuf, flowId) == BRCM_OK &&
            brcm_msgbuf_flowring_is_delete_pending(&DevCtx->MsgBuf, flowId)) {
            DevCtx->DeletingTxFlowId = flowId;
        }
    }
}

static BOOLEAN WlanEnqueueSimpleWorkLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ APPLE_WLAN_WORK_KIND Kind,
    _In_ UINT16 MsgId,
    _In_ UINT16 PortId,
    _In_ UINT32 TransactionId,
    _In_ BOOLEAN FlagValue,
    _In_reads_opt_(6) const UCHAR *PeerBssid)
{
    if (DevCtx == NULL || DevCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
        return FALSE;
    }

    PAPPLE_WLAN_WORK_ENTRY slot = &DevCtx->WorkQueue[DevCtx->WorkQueueTail];
    RtlZeroMemory(slot, sizeof(*slot));
    slot->Kind          = Kind;
    slot->MsgId         = MsgId;
    slot->PortId        = PortId;
    slot->TransactionId = TransactionId;
    slot->RadioOn       = FlagValue;
    slot->AssocSuccess  = FlagValue;
    if (PeerBssid != NULL) {
        RtlCopyMemory(slot->PeerBssid, PeerBssid, 6U);
    }

    DevCtx->WorkQueueTail = (DevCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
    DevCtx->WorkQueueCount++;
    return TRUE;
}

static VOID WlanKickWorkItem(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdiWorkItem == WDF_NO_HANDLE || DevCtx->DeviceQuiesced) {
        return;
    }

    BOOLEAN hasWork = FALSE;
    WdfSpinLockAcquire(DevCtx->HwLock);
    hasWork = ((DevCtx->WorkQueueCount > 0U || DevCtx->FwRecoveryPending) &&
               !DevCtx->DeviceQuiesced)
                  ? TRUE
                  : FALSE;
    WdfSpinLockRelease(DevCtx->HwLock);

    if (hasWork) {
        WdfWorkItemEnqueue(DevCtx->WdiWorkItem);
    }
}

static BOOLEAN WlanDetectFwTrapLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->DeviceQuiesced || !DevCtx->MsgBuf.initialized) {
        return FALSE;
    }
    if (DevCtx->FwTrapDetected) {
        return TRUE;
    }

    brcm_fw_trap_info_t trapInfo;
    if (!brcm_msgbuf_check_fw_trap(&DevCtx->MsgBuf, &trapInfo)) {
        return FALSE;
    }

    DevCtx->FwTrapDetected = TRUE;
    DevCtx->FwTrapCount++;
    DevCtx->LastTrapAddr   = trapInfo.trap_addr;
    DevCtx->LastTrapFlags  = trapInfo.shared_flags;
    DevCtx->LastTrapD2hMb  = trapInfo.d2h_mb_data;

    (void)KeSetEvent(&DevCtx->IoctlCompleteEvent, IO_NO_INCREMENT, FALSE);
    (void)KeSetEvent(&DevCtx->FlowRingEvent, IO_NO_INCREMENT, FALSE);

    if (!DevCtx->FwRecoveryPending) {
        DevCtx->FwRecoveryPending = TRUE;
        (void)WlanEnqueueSimpleWorkLocked(DevCtx,
                                          APPLE_WLAN_WORK_FW_TRAP_RECOVERY,
                                          0U,
                                          DevCtx->StationPortId,
                                          0U,
                                          FALSE,
                                          NULL);
    }
    return TRUE;
}

static VOID WlanSetConnectStepName(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_z_ const char *StepName)
{
    if (DevCtx == NULL || StepName == NULL) {
        return;
    }
    WdfSpinLockAcquire(DevCtx->HwLock);
    size_t i = 0U;
    while (i < (sizeof(DevCtx->LastConnectStepName) - 1U) && StepName[i] != '\0') {
        DevCtx->LastConnectStepName[i] = StepName[i];
        i++;
    }
    DevCtx->LastConnectStepName[i] = '\0';
    WdfSpinLockRelease(DevCtx->HwLock);
}

static VOID WlanNotifyAllTxQueues(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->HwLock == WDF_NO_HANDLE || DevCtx->DeviceQuiesced) {
        return;
    }

    NETPACKETQUEUE queues[APPLE_WLAN_MAX_TX_QUEUES];
    WdfSpinLockAcquire(DevCtx->HwLock);
    for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
        queues[i] = DevCtx->TxQueues[i];
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
        if (queues[i] != WDF_NO_HANDLE) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(queues[i]);
        }
    }
}

static BOOLEAN WlanIngestWlEventLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_bytes_(RawLen) const uint8_t *RxPtr,
    _In_ SIZE_T RawLen,
    _Out_opt_ PBOOLEAN OutIndicateBssList)
{
    if (OutIndicateBssList != NULL) {
        *OutIndicateBssList = FALSE;
    }
    if (RawLen < 72U || RxPtr[12] != 0x88U || RxPtr[13] != 0x6CU) {
        return FALSE;
    }

    brcm_wl_event_t wlEvt;
    if (brcm_msgbuf_parse_wl_event(RxPtr, RawLen, &wlEvt) != BRCM_OK) {
        return FALSE;
    }

    DevCtx->EventsSeen++;

    if (wlEvt.event_type == BRCM_EV_ESCAN_RESULT) {
        BOOLEAN wasDone = DevCtx->BssCache.scan_complete ? TRUE : FALSE;
        (void)brcm_bss_cache_ingest_escan(&DevCtx->BssCache, &wlEvt);
        if (!wasDone && DevCtx->BssCache.scan_complete) {
            if (DevCtx->BssCache.count > 0U) {
                DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_BSS_LIST;
                if (OutIndicateBssList != NULL) {
                    *OutIndicateBssList = TRUE;
                }
            }
            if (DevCtx->ScanTaskPending) {
                DevCtx->PendingScanStatus = (wlEvt.status == BRCM_E_STATUS_ABORT)
                                                ? NDIS_STATUS_REQUEST_ABORTED
                                                : NDIS_STATUS_SUCCESS;
                DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_SCAN_COMPLETE;
            }
        }
    } else if (wlEvt.event_type == BRCM_EV_SCAN_COMPLETE) {
        DevCtx->BssCache.scan_in_progress = false;
        DevCtx->BssCache.scan_complete    = true;
        if (DevCtx->BssCache.count > 0U) {
            DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_BSS_LIST;
            if (OutIndicateBssList != NULL) {
                *OutIndicateBssList = TRUE;
            }
        }
        if (DevCtx->ScanTaskPending) {
            DevCtx->PendingScanStatus = (wlEvt.status == BRCM_E_STATUS_SUCCESS)
                                            ? NDIS_STATUS_SUCCESS
                                            : NDIS_STATUS_FAILURE;
            DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_SCAN_COMPLETE;
        }
    } else if (wlEvt.event_type == BRCM_EV_SET_SSID) {
        DevCtx->AssocStatus = wlEvt.status;
        if (wlEvt.status == BRCM_E_STATUS_SUCCESS) {
            DevCtx->Connected   = TRUE;
            DevCtx->AssocFailed = FALSE;
            if (WlanDiagHasNonZeroMac(wlEvt.addr)) {
                RtlCopyMemory(DevCtx->ConnectedBssid, wlEvt.addr, 6U);
            }
            const brcm_bss_entry_t *cached = WlanFindCachedBssLocked(
                DevCtx,
                DevCtx->ConnectedBssid,
                DevCtx->TargetSsid,
                DevCtx->TargetSsidLen);
            if (cached != NULL) {
                if (!WlanDiagHasNonZeroMac(DevCtx->ConnectedBssid)) {
                    RtlCopyMemory(DevCtx->ConnectedBssid, cached->bssid, 6U);
                }
                if (cached->channel != 0U) {
                    DevCtx->ConnectedChannel = cached->channel;
                }
                if (cached->band != 0U) {
                    DevCtx->ConnectedBand = cached->band;
                }
                if (cached->chanspec != 0U) {
                    DevCtx->ConnectedChanspec = cached->chanspec;
                }
                if (cached->rssi != 0) {
                    DevCtx->ConnectedRssi = cached->rssi;
                }
            }
            DevCtx->SaeInProgress        = FALSE;
            DevCtx->PendingConnectStatus = NDIS_STATUS_SUCCESS;
            /* Offload FlowRing creation + wait + WifiAdapterAddPeer + ASSOC_RESULT +
             * MediaConnectState + LINK_STATE_CHANGE + CONNECT M4 to PASSIVE_LEVEL WdiWorkItem. */
            if (!WlanEnqueueSimpleWorkLocked(DevCtx,
                                             APPLE_WLAN_WORK_ASSOC_COMPLETE,
                                             (DevCtx->ActiveConnectMsgId != 0U)
                                                 ? DevCtx->ActiveConnectMsgId
                                                 : WDI_TASK_CONNECT,
                                             (DevCtx->ActiveConnectPortId != 0U)
                                                 ? DevCtx->ActiveConnectPortId
                                                 : DevCtx->StationPortId,
                                             DevCtx->ActiveConnectTxId,
                                             TRUE,
                                             DevCtx->ConnectedBssid)) {
                DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_ASSOC_RESULT;
                if (DevCtx->ConnectTaskPending) {
                    DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_CONNECT_COMPLETE;
                }
            }
        } else {
            DevCtx->Connected            = FALSE;
            DevCtx->AssocFailed          = TRUE;
            DevCtx->SaeInProgress        = FALSE;
            DevCtx->PendingConnectStatus = NDIS_STATUS_FAILURE;
            if (!WlanEnqueueSimpleWorkLocked(DevCtx,
                                             APPLE_WLAN_WORK_ASSOC_COMPLETE,
                                             (DevCtx->ActiveConnectMsgId != 0U)
                                                 ? DevCtx->ActiveConnectMsgId
                                                 : WDI_TASK_CONNECT,
                                             (DevCtx->ActiveConnectPortId != 0U)
                                                 ? DevCtx->ActiveConnectPortId
                                                 : DevCtx->StationPortId,
                                             DevCtx->ActiveConnectTxId,
                                             FALSE,
                                             DevCtx->ConnectedBssid)) {
                DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_ASSOC_RESULT;
                if (DevCtx->ConnectTaskPending) {
                    DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_CONNECT_COMPLETE;
                }
            }
        }
    } else if (wlEvt.event_type == BRCM_EV_ASSOC_REQ_IE) {
        if (wlEvt.payload != NULL && wlEvt.payload_len >= 2U) {
            size_t trimmed = brcm_msgbuf_trim_assoc_ies(wlEvt.payload,
                                                        wlEvt.payload_len,
                                                        wlEvt.payload_len,
                                                        false);
            if (trimmed > 0U && trimmed <= sizeof(DevCtx->AssocReqIes)) {
                RtlCopyMemory(DevCtx->AssocReqIes, wlEvt.payload, trimmed);
                DevCtx->AssocReqIesLen = (UINT16)trimmed;
                if (DevCtx->TargetAuthAlgo != BRCM_WDI_AUTH_OPEN ||
                    DevCtx->TargetCipherAlgo != BRCM_WDI_CIPHER_NONE) {
                    DevCtx->LastSecAssocReqIeLen = (ULONG)trimmed;
                }
            }
        }
    } else if (wlEvt.event_type == BRCM_EV_ASSOC_RESP_IE) {
        if (wlEvt.payload != NULL && wlEvt.payload_len >= 2U) {
            size_t trimmed = brcm_msgbuf_trim_assoc_ies(wlEvt.payload,
                                                        wlEvt.payload_len,
                                                        wlEvt.payload_len,
                                                        true);
            if (trimmed > 0U && trimmed <= sizeof(DevCtx->AssocRespIes)) {
                RtlCopyMemory(DevCtx->AssocRespIes, wlEvt.payload, trimmed);
                DevCtx->AssocRespIesLen = (UINT16)trimmed;
                if (DevCtx->TargetAuthAlgo != BRCM_WDI_AUTH_OPEN ||
                    DevCtx->TargetCipherAlgo != BRCM_WDI_CIPHER_NONE) {
                    DevCtx->LastSecAssocRespIeLen = (ULONG)trimmed;
                }
            }
        }
    } else if (wlEvt.event_type == BRCM_EV_ASSOC) {
        DevCtx->AssocStatus = wlEvt.status;
        if (WlanDiagHasNonZeroMac(wlEvt.addr)) {
            RtlCopyMemory(DevCtx->ConnectedBssid, wlEvt.addr, 6U);
        }
    } else if (wlEvt.event_type == BRCM_EV_LINK) {
        BOOLEAN prevLink = DevCtx->LinkUp;
        DevCtx->LinkUp = (wlEvt.status == BRCM_E_STATUS_SUCCESS && wlEvt.reason == 0U)
                             ? TRUE
                             : FALSE;
        if (DevCtx->LinkUp && WlanDiagHasNonZeroMac(wlEvt.addr)) {
            RtlCopyMemory(DevCtx->ConnectedBssid, wlEvt.addr, 6U);
        }
        /* Only send unsolicited LINK_STATE_CHANGE from BRCM_EV_LINK once WifiAdapterAddPeer
         * has registered the AP peer; initial LINK_STATE_CHANGE runs inside ASSOC_COMPLETE. */
        if (DevCtx->LinkUp != prevLink && DevCtx->PeerAdded) {
            DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_LINK_STATE;
        }
    } else if (wlEvt.event_type == BRCM_EV_ROAM) {
        /* Autonomous firmware roam event (if enabled via RoamOff=0 registry override):
         * sync ConnectedBssid, WiFiCx peer, and TX FlowRing DA so data path never wedges. */
        if (wlEvt.status == BRCM_E_STATUS_SUCCESS && WlanDiagHasNonZeroMac(wlEvt.addr)) {
            BOOLEAN bssidChanged = (RtlCompareMemory(DevCtx->ConnectedBssid, wlEvt.addr, 6U) != 6U)
                                       ? TRUE
                                       : FALSE;
            RtlCopyMemory(DevCtx->ConnectedBssid, wlEvt.addr, 6U);
            const brcm_bss_entry_t *cached = WlanFindCachedBssLocked(
                DevCtx,
                DevCtx->ConnectedBssid,
                DevCtx->TargetSsid,
                DevCtx->TargetSsidLen);
            if (cached != NULL) {
                if (cached->channel != 0U) {
                    DevCtx->ConnectedChannel = cached->channel;
                }
                if (cached->band != 0U) {
                    DevCtx->ConnectedBand = cached->band;
                }
                if (cached->chanspec != 0U) {
                    DevCtx->ConnectedChanspec = cached->chanspec;
                }
                if (cached->rssi != 0) {
                    DevCtx->ConnectedRssi = cached->rssi;
                }
            }
            if (DevCtx->Connected && (bssidChanged || DevCtx->ActiveTxFlowId != 0U)) {
                (void)WlanEnqueueSimpleWorkLocked(DevCtx,
                                                  APPLE_WLAN_WORK_ROAM_SYNC,
                                                  0U,
                                                  (DevCtx->StationPortId != 0U)
                                                      ? DevCtx->StationPortId
                                                      : DevCtx->ActiveConnectPortId,
                                                  0U,
                                                  TRUE,
                                                  DevCtx->ConnectedBssid);
            }
        } else if (wlEvt.status != BRCM_E_STATUS_SUCCESS) {
            DevCtx->AssocStatus = wlEvt.status;
        }
    } else if (wlEvt.event_type == BRCM_EV_DEAUTH ||
               wlEvt.event_type == BRCM_EV_DEAUTH_IND ||
               wlEvt.event_type == BRCM_EV_DISASSOC_IND) {
        BOOLEAN wasConnected = DevCtx->Connected;
        DevCtx->Connected          = FALSE;
        DevCtx->LinkUp             = FALSE;
        DevCtx->AssocIndicated     = FALSE;
        brcm_eapol_rx_queue_clear(&DevCtx->EapolRxHold);
        DevCtx->AssocStatus        = wlEvt.reason;
        DevCtx->LastDisassocReason = wlEvt.reason;
        if (WlanDiagHasNonZeroMac(wlEvt.addr)) {
            RtlCopyMemory(DevCtx->ConnectedBssid, wlEvt.addr, 6U);
        }
        if (wasConnected || DevCtx->PeerAdded || DevCtx->ActiveTxFlowId != 0U) {
            if (!WlanEnqueueSimpleWorkLocked(DevCtx,
                                             APPLE_WLAN_WORK_DISASSOC_CLEANUP,
                                             0U,
                                             (DevCtx->StationPortId != 0U)
                                                 ? DevCtx->StationPortId
                                                 : DevCtx->ActiveConnectPortId,
                                             0U,
                                             wasConnected,
                                             DevCtx->ConnectedBssid)) {
                WlanTeardownTxFlowRingLocked(DevCtx);
                if (wasConnected) {
                    DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_DISASSOC;
                }
            }
        }
        if (DevCtx->DisconnectTaskPending) {
            DevCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_DISCONNECT_COMPLETE;
        }
    } else if (wlEvt.event_type == BRCM_EV_EXT_AUTH_REQ) {
        /* Firmware requests external WPA3-SAE Commit parameters from Windows OS */
        brcm_ext_auth_req_t extReq;
        if (brcm_msgbuf_parse_ext_auth_req(&wlEvt, &extReq) == BRCM_OK &&
            DevCtx->WorkQueueCount < APPLE_WLAN_WORK_QUEUE_DEPTH) {
            PAPPLE_WLAN_WORK_ENTRY slot = &DevCtx->WorkQueue[DevCtx->WorkQueueTail];
            RtlZeroMemory(slot, sizeof(*slot));
            slot->Kind   = APPLE_WLAN_WORK_SAE_IND;
            slot->PortId = (DevCtx->ActiveConnectPortId != 0U)
                               ? DevCtx->ActiveConnectPortId
                               : DevCtx->StationPortId;
            if (WlanDiagHasNonZeroMac(extReq.bssid)) {
                RtlCopyMemory(slot->u.SaeInd.Bssid, extReq.bssid, 6U);
                RtlCopyMemory(DevCtx->SaePeerBssid, extReq.bssid, 6U);
            } else {
                RtlCopyMemory(slot->u.SaeInd.Bssid, DevCtx->ConnectedBssid, 6U);
                RtlCopyMemory(DevCtx->SaePeerBssid, DevCtx->ConnectedBssid, 6U);
            }
            DevCtx->SaeInProgress = (extReq.action == 0U) ? TRUE : FALSE;
            slot->u.SaeInd.IndType = (extReq.action == 0U)
                                         ? BRCM_WDI_SAE_IND_COMMIT_PARAMS_NEEDED
                                         : BRCM_WDI_SAE_IND_ERROR;
            slot->u.SaeInd.SaeStatus = (extReq.action == 0U) ? 0U : 1U;
            DevCtx->WorkQueueTail = (DevCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
            DevCtx->WorkQueueCount++;
        }
    } else if (wlEvt.event_type == BRCM_EV_EXT_AUTH_FRAME_RX) {
        /* Peer AP returned an IEEE 802.11 SAE Commit (seq=1) or Confirm (seq=2) auth frame */
        brcm_sae_auth_frame_t saeRx;
        if (wlEvt.payload != NULL && wlEvt.payload_len >= 6U &&
            brcm_msgbuf_parse_sae_auth_frame(wlEvt.payload, wlEvt.payload_len, &saeRx) == BRCM_OK &&
            DevCtx->WorkQueueCount < APPLE_WLAN_WORK_QUEUE_DEPTH) {
            PAPPLE_WLAN_WORK_ENTRY slot = &DevCtx->WorkQueue[DevCtx->WorkQueueTail];
            RtlZeroMemory(slot, sizeof(*slot));
            slot->Kind   = APPLE_WLAN_WORK_SAE_IND;
            slot->PortId = (DevCtx->ActiveConnectPortId != 0U)
                               ? DevCtx->ActiveConnectPortId
                               : DevCtx->StationPortId;
            if (WlanDiagHasNonZeroMac(wlEvt.addr)) {
                RtlCopyMemory(slot->u.SaeInd.Bssid, wlEvt.addr, 6U);
            } else {
                RtlCopyMemory(slot->u.SaeInd.Bssid, DevCtx->SaePeerBssid, 6U);
            }
            slot->u.SaeInd.HasRxFrame = TRUE;
            slot->u.SaeInd.RxFrame    = saeRx;
            slot->u.SaeInd.SaeStatus  = (UINT32)saeRx.status_code;
            if (saeRx.auth_seq == 1U) {
                slot->u.SaeInd.IndType = BRCM_WDI_SAE_IND_COMMIT_RESPONSE;
            } else if (saeRx.auth_seq == 2U) {
                slot->u.SaeInd.IndType = BRCM_WDI_SAE_IND_CONFIRM_RESPONSE;
            } else {
                slot->u.SaeInd.IndType = BRCM_WDI_SAE_IND_ERROR;
            }
            DevCtx->WorkQueueTail = (DevCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
            DevCtx->WorkQueueCount++;
        }
    } else if (wlEvt.event_type == BRCM_EV_PFN_NET_FOUND) {
        /* Preferred Network Offload matched a saved SSID during low-power scan */
        DevCtx->EventsSeen++;
    } else if (wlEvt.event_type == BRCM_EV_ACTION_FRAME ||
               wlEvt.event_type == BRCM_EV_ASSOC_IND ||
               wlEvt.event_type == BRCM_EV_REASSOC_IND) {
        /* P2P Action Frame / SoftAP client association request event recorded */
        DevCtx->EventsSeen++;
    }

    return TRUE;
}

static BOOLEAN WlanTrackEapolRxLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_bytes_(RawLen) const uint8_t *EthPtr,
    _In_ SIZE_T RawLen)
{
    uint16_t keyInfo = 0U;
    if (!brcm_eapol_parse_eth_key_info(EthPtr, RawLen, &keyInfo)) {
        return FALSE;
    }
    DevCtx->EapolRxCount++;
    if (keyInfo != 0U) {
        if (DevCtx->EapolRxFirstKeyInfo == 0U) {
            DevCtx->EapolRxFirstKeyInfo = (ULONG)keyInfo;
        }
        DevCtx->EapolRxLastKeyInfo = (ULONG)keyInfo;
    }
    if (DevCtx->DiagRegistryEnabled) {
        DevCtx->DiagPublishRequested = TRUE;
    }
    return TRUE;
}

static VOID WlanTrackEapolTxLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_bytes_(EthLen) const uint8_t *EthPtr,
    _In_ SIZE_T EthLen)
{
    uint16_t keyInfo = 0U;
    if (!brcm_eapol_parse_eth_key_info(EthPtr, EthLen, &keyInfo)) {
        return;
    }
    DevCtx->EapolTxCount++;
    if (keyInfo != 0U) {
        if (DevCtx->EapolTxFirstKeyInfo == 0U) {
            DevCtx->EapolTxFirstKeyInfo = (ULONG)keyInfo;
        }
        DevCtx->EapolTxLastKeyInfo = (ULONG)keyInfo;
        /* EAPOL-Key M4 (Secure=1, MIC=1, Pairwise=1, Ack=0, Install=0 -> 0x0308..0x030B) */
        if ((keyInfo & 0x03C8U) == 0x0308U) {
            DevCtx->EapolTxM4Count++;
        }
    }
    if (DevCtx->DiagRegistryEnabled) {
        DevCtx->DiagPublishRequested = TRUE;
    }
}

static UINT32 WlanRetryPendingRepostsLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN CommitAndBell)
{
    if (DevCtx == NULL || !DevCtx->FwReady || !DevCtx->MsgBuf.initialized) {
        return 0U;
    }
    (void)brcm_msgbuf_repost_pending_ctrl_bufs(&DevCtx->MsgBuf);
    if (DevCtx->RxSlabIova == 0ULL) {
        return 0U;
    }
    return brcm_rx_repost_tracker_retry(&DevCtx->RxRepostTracker,
                                        &DevCtx->MsgBuf,
                                        DevCtx->RxSlabIova,
                                        APPLE_WLAN_RX_BUF_BYTES,
                                        CommitAndBell ? true : false);
}

static VOID WlanDiagPumpRxLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (!DevCtx->FwReady || !DevCtx->MsgBuf.initialized || DevCtx->RxSlabVa == NULL) {
        return;
    }

    UINT32 rxReposted = WlanRetryPendingRepostsLocked(DevCtx, FALSE);
    uint32_t reaped = 0U;
    if (brcm_msgbuf_rx_reap_batch(&DevCtx->MsgBuf,
                                  DevCtx->RxReapBatch,
                                  APPLE_WLAN_REAP_BATCH_MAX,
                                  &reaped) == BRCM_OK) {
        for (uint32_t i = 0U; i < reaped; i++) {
            const brcm_rx_completion_t *rxc = &DevCtx->RxReapBatch[i];
            if (rxc->pktid >= 1U && rxc->pktid <= APPLE_WLAN_RX_POOL_COUNT) {
                if (rxc->data_offset <= APPLE_WLAN_RX_BUF_BYTES &&
                    rxc->data_len <= (APPLE_WLAN_RX_BUF_BYTES - rxc->data_offset)) {
                    SIZE_T slabOff = ((SIZE_T)(rxc->pktid - 1U) * APPLE_WLAN_RX_BUF_BYTES) +
                                     (SIZE_T)rxc->data_offset;
                    SIZE_T rawLen  = (SIZE_T)rxc->data_len;
                    if (slabOff <= DevCtx->RxSlabBytes &&
                        rawLen <= (DevCtx->RxSlabBytes - slabOff)) {
                        const uint8_t *rxPtr = DevCtx->RxSlabVa + slabOff;
                        if (!WlanIngestWlEventLocked(DevCtx, rxPtr, rawLen, NULL)) {
                            DevCtx->RxEatenDiagPump++;
                            /* NEVER drop early EAPOL M1 (0x888E) arriving while NetAdapterCx RxQueue
                             * is not yet created: buffer it for immediate replay once AssocIndicated! */
                            if (WlanTrackEapolRxLocked(DevCtx, rxPtr, rawLen)) {
                                if (brcm_eapol_rx_queue_push(&DevCtx->EapolRxHold, rxPtr, rawLen)) {
                                    DevCtx->EapolRxBufferedPreAssoc++;
                                } else {
                                    DevCtx->EapolRxDroppedPreAssoc++;
                                }
                            }
                        }
                    }
                }

                UINT32 slotIdx = rxc->pktid - 1U;
                UINT64 bufIova = DevCtx->RxSlabIova + ((UINT64)slotIdx * APPLE_WLAN_RX_BUF_BYTES);
                if (brcm_msgbuf_post_rx_buf_batch(&DevCtx->MsgBuf,
                                                  rxc->pktid,
                                                  bufIova,
                                                  APPLE_WLAN_RX_BUF_BYTES) == BRCM_OK) {
                    rxReposted++;
                } else {
                    brcm_rx_repost_tracker_mark(&DevCtx->RxRepostTracker, slotIdx);
                }
            }
        }
    }

    if (rxReposted > 0U) {
        (void)brcm_msgbuf_commit_rx_post(&DevCtx->MsgBuf, true);
    }
}

/* ==========================================================================
 * Strict 1-IOCTL-at-a-Time PASSIVE_LEVEL Control Engine (BCM4387 WCC Safe)
 * ========================================================================== */

typedef brcm_status_t (*WLAN_IOCTL_SUBMIT_FN)(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId);

static brcm_status_t WlanExecIoctlSync(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ WLAN_IOCTL_SUBMIT_FN SubmitFn,
    _In_opt_ const VOID *SubmitCtx,
    _In_ ULONG TimeoutMs,
    _Out_opt_ int16_t *OutFwStatus,
    _Out_writes_bytes_opt_(RespCap) PUCHAR OutRespBuf,
    _In_ SIZE_T RespCap,
    _Out_opt_ uint16_t *OutRespLen)
{
    if (OutFwStatus != NULL) {
        *OutFwStatus = 0;
    }
    if (OutRespLen != NULL) {
        *OutRespLen = 0U;
    }
    if (OutRespBuf != NULL && RespCap > 0U) {
        RtlZeroMemory(OutRespBuf, RespCap);
    }
    if (DevCtx == NULL || SubmitFn == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return BRCM_ERR_INVALID_ARG;
    }

    (void)KeWaitForSingleObject(&DevCtx->IoctlMutex, Executive, KernelMode, FALSE, NULL);

    if (!DevCtx->MsgBuf.initialized || DevCtx->DeviceQuiesced ||
        InterlockedCompareExchange(&DevCtx->DiagStopping, 0, 0) != 0) {
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        return BRCM_ERR_NOT_READY;
    }

    uint16_t transId = 0U;
    brcm_status_t submitSt = BRCM_ERR_HW_FAULT;
    BOOLEAN preTrapped = FALSE;

    WdfSpinLockAcquire(DevCtx->HwLock);
    if (WlanDetectFwTrapLocked(DevCtx)) {
        preTrapped = TRUE;
    } else {
        WlanDrainControlCompletionsLocked(DevCtx, 0U, NULL);
        DevCtx->SyncIoctlDone    = FALSE;
        DevCtx->SyncIoctlStatus  = 0;
        DevCtx->SyncIoctlRespLen = 0U;
        DevCtx->SyncIoctlTransId = 0U;
        KeClearEvent(&DevCtx->IoctlCompleteEvent);

        submitSt = SubmitFn(DevCtx, SubmitCtx, &transId);
        if (submitSt == BRCM_OK && transId != 0U) {
            DevCtx->SyncIoctlTransId = transId;
        }
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    if (preTrapped) {
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        WlanKickWorkItem(DevCtx);
        return BRCM_ERR_HW_FAULT;
    }

    if (submitSt != BRCM_OK || transId == 0U) {
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        return (submitSt == BRCM_OK) ? BRCM_ERR_HW_FAULT : submitSt;
    }

    BOOLEAN done = FALSE;
    BOOLEAN aborted = FALSE;
    BOOLEAN fwTrapped = FALSE;
    int16_t fwStatus = 0;
    uint16_t respLen = 0U;
    ULONGLONG deadlineTicks = KeQueryInterruptTime() + ((ULONGLONG)TimeoutMs * 10000ULL);

    for (;;) {
        if (DevCtx->DeviceQuiesced || !DevCtx->MsgBuf.initialized ||
            InterlockedCompareExchange(&DevCtx->DiagStopping, 0, 0) != 0) {
            aborted = TRUE;
            break;
        }

        WdfSpinLockAcquire(DevCtx->HwLock);
        WlanDrainControlCompletionsLocked(DevCtx, 0U, NULL);
        if (DevCtx->SyncIoctlDone) {
            fwStatus = DevCtx->SyncIoctlStatus;
            respLen  = DevCtx->SyncIoctlRespLen;
            if (OutRespBuf != NULL && RespCap > 0U && respLen > 0U) {
                SIZE_T toCopy = (respLen < RespCap) ? (SIZE_T)respLen : RespCap;
                RtlCopyMemory(OutRespBuf, DevCtx->SyncIoctlRespBuf, toCopy);
            }
            DevCtx->SyncIoctlTransId = 0U;
            done = TRUE;
        } else if (!brcm_msgbuf_ioctl_is_pending(&DevCtx->MsgBuf, transId)) {
            fwStatus = DevCtx->SyncIoctlStatus;
            DevCtx->SyncIoctlTransId = 0U;
            done = TRUE;
        } else if (WlanDetectFwTrapLocked(DevCtx)) {
            fwTrapped = TRUE;
            aborted   = TRUE;
        }
        WdfSpinLockRelease(DevCtx->HwLock);

        if (done || fwTrapped) {
            break;
        }
        if (KeQueryInterruptTime() >= deadlineTicks) {
            break;
        }

        LARGE_INTEGER waitSlice;
        waitSlice.QuadPart = -50000LL; /* 5 ms poll slice; woken instantly by MSI DPC */
        (void)KeWaitForSingleObject(&DevCtx->IoctlCompleteEvent,
                                    Executive,
                                    KernelMode,
                                    FALSE,
                                    &waitSlice);
    }

    if (!done) {
        WdfSpinLockAcquire(DevCtx->HwLock);
        if (DevCtx->SyncIoctlTransId == transId) {
            DevCtx->SyncIoctlTransId = 0U;
        }
        if (DevCtx->MsgBuf.initialized && brcm_msgbuf_ioctl_is_pending(&DevCtx->MsgBuf, transId)) {
            brcm_msgbuf_ioctl_cancel(&DevCtx->MsgBuf, transId);
        }
        WdfSpinLockRelease(DevCtx->HwLock);
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        if (fwTrapped || !aborted) {
            WlanKickWorkItem(DevCtx);
        }
        if (fwTrapped) {
            return BRCM_ERR_HW_FAULT;
        }
        return aborted ? BRCM_ERR_NOT_READY : BRCM_ERR_TIMEOUT;
    }

    if (OutFwStatus != NULL) {
        *OutFwStatus = fwStatus;
    }
    if (OutRespLen != NULL) {
        *OutRespLen = respLen;
    }

    (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
    WlanKickWorkItem(DevCtx);
    return BRCM_OK;
}

typedef struct _WLAN_IOVAR_U32_ARG {
    const char *Name;
    uint32_t    Value;
} WLAN_IOVAR_U32_ARG;

typedef struct _WLAN_IOVAR_BLOB_ARG {
    const char *Name;
    const VOID *Data;
    size_t      DataLen;
} WLAN_IOVAR_BLOB_ARG;

typedef struct _WLAN_IOVAR_GET_ARG {
    const char *Name;
    size_t      MinRespBytes;
} WLAN_IOVAR_GET_ARG;

typedef struct _WLAN_BW_CAP_ARG {
    uint32_t Band;
    uint32_t Mask;
} WLAN_BW_CAP_ARG;

typedef struct _WLAN_WPAIE_ARG {
    const uint8_t *Ie;
    size_t         IeLen;
} WLAN_WPAIE_ARG;

typedef struct _WLAN_ESCAN_ARG {
    const brcm_scan_params_t *Params;
    uint16_t                  SyncId;
    uint8_t                   ScanVer;
} WLAN_ESCAN_ARG;

typedef struct _WLAN_JOIN_OP_ARG {
    const brcm_connect_params_t *Params;
    brcm_join_op_kind_t          OpKind;
} WLAN_JOIN_OP_ARG;

typedef struct _WLAN_DISASSOC_ARG {
    const uint8_t *Bssid;
    uint16_t       Reason;
} WLAN_DISASSOC_ARG;

static brcm_status_t WlanSubmitGetMac(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    UNREFERENCED_PARAMETER(Ctx);
    *OutTransId = 0U;
    brcm_status_t st = brcm_msgbuf_cmd_get_mac(&DevCtx->MsgBuf, 0U, OutTransId);
    if (st == BRCM_OK && *OutTransId != 0U) {
        DevCtx->MacIoctlTransId = *OutTransId;
    }
    return st;
}

static brcm_status_t WlanSubmitEnableEvents(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    UNREFERENCED_PARAMETER(Ctx);
    *OutTransId = 0U;
    if (DevCtx->EventMsgsNegotiated) {
        return brcm_msgbuf_enable_events_ex(&DevCtx->MsgBuf, 0U,
                                            DevCtx->EventMsgsUseExt ? true : false,
                                            DevCtx->EventMsgsLen, OutTransId);
    }
    return brcm_msgbuf_enable_events(&DevCtx->MsgBuf, 0U, OutTransId);
}

typedef struct _WLAN_EVENTMSGS_ARG {
    bool    UseExt;
    uint8_t MaskLen;
} WLAN_EVENTMSGS_ARG;

static brcm_status_t WlanSubmitEnableEventsEx(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_EVENTMSGS_ARG *arg = (const WLAN_EVENTMSGS_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_enable_events_ex(&DevCtx->MsgBuf, 0U, arg->UseExt, arg->MaskLen, OutTransId);
}

/* Negotiate the firmware event-mask IOVAR once: legacy "event_msgs" (27B, WCC 20.x) first,
 * then "event_msgs_ext" (BCM4388C2 FW 23.x returns BCME_UNSUPPORTED for event_msgs). */
static VOID WlanSyncEnableEvents(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx, _In_ ULONG TimeoutMs)
{
    int16_t fwSt = 0;
    if (DevCtx->EventMsgsNegotiated) {
        (void)WlanExecIoctlSync(DevCtx, WlanSubmitEnableEvents, NULL, TimeoutMs, &fwSt, NULL, 0U, NULL);
        DevCtx->EventMsgsLastErr = (LONG)fwSt;
        return;
    }
    static const WLAN_EVENTMSGS_ARG kTry[] = {
        { false, 27U }, { true, 27U }, { true, 32U }, { true, 40U }, { true, 64U },
        { false, 32U }, { false, 40U }
    };
    for (size_t i = 0U; i < ARRAYSIZE(kTry); i++) {
        brcm_status_t st = WlanExecIoctlSync(DevCtx, WlanSubmitEnableEventsEx, &kTry[i],
                                             TimeoutMs, &fwSt, NULL, 0U, NULL);
        DevCtx->EventMsgsLastErr = (st == BRCM_OK) ? (LONG)fwSt : (LONG)st;
        DevCtx->EventMsgsUseExt  = kTry[i].UseExt ? TRUE : FALSE;
        DevCtx->EventMsgsLen     = kTry[i].MaskLen;
        if (st == BRCM_OK && fwSt == 0) {
            DevCtx->EventMsgsNegotiated = TRUE;
            break;
        }
        if (st != BRCM_OK) {
            break;
        }
    }
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
               "AppleWlanBt: event mask negotiated=%u ext=%u len=%u err=%d\n",
               (unsigned)DevCtx->EventMsgsNegotiated, (unsigned)DevCtx->EventMsgsUseExt,
               (unsigned)DevCtx->EventMsgsLen, (int)DevCtx->EventMsgsLastErr);
}

static brcm_status_t WlanSubmitIovarU32(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_IOVAR_U32_ARG *arg = (const WLAN_IOVAR_U32_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Name == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_iovar_set_u32(&DevCtx->MsgBuf, 0U, arg->Name, arg->Value, OutTransId);
}

static brcm_status_t WlanSubmitIovarBlob(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_IOVAR_BLOB_ARG *arg = (const WLAN_IOVAR_BLOB_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Name == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_iovar_set(&DevCtx->MsgBuf, 0U, arg->Name, arg->Data, arg->DataLen, OutTransId);
}

static brcm_status_t WlanSubmitIovarGet(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_IOVAR_GET_ARG *arg = (const WLAN_IOVAR_GET_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Name == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_iovar_get(&DevCtx->MsgBuf, 0U, arg->Name, arg->MinRespBytes, OutTransId);
}

static brcm_status_t WlanSubmitSetInfra(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *val = (const uint32_t *)Ctx;
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_set_infra(&DevCtx->MsgBuf, 0U, (val != NULL && *val != 0U), OutTransId);
}

static brcm_status_t WlanSubmitSetAuth(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *val = (const uint32_t *)Ctx;
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_set_auth(&DevCtx->MsgBuf, 0U, (val != NULL) ? *val : 0U, OutTransId);
}

static brcm_status_t WlanSubmitSetWsec(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *val = (const uint32_t *)Ctx;
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_set_wsec(&DevCtx->MsgBuf, 0U, (val != NULL) ? *val : 0U, OutTransId);
}

static brcm_status_t WlanSubmitSetWpaAuth(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *val = (const uint32_t *)Ctx;
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_set_wpa_auth(&DevCtx->MsgBuf, 0U, (val != NULL) ? *val : 0U, OutTransId);
}

static brcm_status_t WlanSubmitSetWpaIe(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_WPAIE_ARG *arg = (const WLAN_WPAIE_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL) {
        return brcm_msgbuf_cmd_set_wpaie(&DevCtx->MsgBuf, 0U, NULL, 0U, OutTransId);
    }
    return brcm_msgbuf_cmd_set_wpaie(&DevCtx->MsgBuf, 0U, arg->Ie, arg->IeLen, OutTransId);
}

static brcm_status_t WlanSubmitSetWlcUp(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    UNREFERENCED_PARAMETER(Ctx);
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_set_wlc_up(&DevCtx->MsgBuf, 0U, OutTransId);
}

static brcm_status_t WlanSubmitSetWlcDown(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    UNREFERENCED_PARAMETER(Ctx);
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_set_wlc_down(&DevCtx->MsgBuf, 0U, OutTransId);
}

static brcm_status_t WlanSubmitSetPm(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *pmMode = (const uint32_t *)Ctx;
    *OutTransId = 0U;
    if (pmMode == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_set_pm(&DevCtx->MsgBuf, 0U, *pmMode, OutTransId);
}

typedef struct _WLAN_ESCAN_ABORT_ARG {
    uint16_t SyncId;
    uint8_t  ScanVer;
} WLAN_ESCAN_ABORT_ARG;

static brcm_status_t WlanSubmitEscanAbort(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_ESCAN_ABORT_ARG *arg = (const WLAN_ESCAN_ABORT_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_escan_abort(&DevCtx->MsgBuf, 0U, arg->SyncId, arg->ScanVer, OutTransId);
}

static brcm_status_t WlanSubmitSetBwCap(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_BW_CAP_ARG *arg = (const WLAN_BW_CAP_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_set_bw_cap(&DevCtx->MsgBuf, 0U, arg->Band, arg->Mask, OutTransId);
}

static brcm_status_t WlanSubmitEscan(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_ESCAN_ARG *arg = (const WLAN_ESCAN_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Params == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_escan_start_ver(&DevCtx->MsgBuf,
                                       0U,
                                       arg->Params,
                                       arg->SyncId,
                                       arg->ScanVer,
                                       OutTransId);
}

static brcm_status_t WlanSubmitGetScanVer(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    UNREFERENCED_PARAMETER(Ctx);
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_get_scan_ver(&DevCtx->MsgBuf, 0U, OutTransId);
}

static brcm_status_t WlanSubmitGetJoinVer(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    UNREFERENCED_PARAMETER(Ctx);
    *OutTransId = 0U;
    return brcm_msgbuf_cmd_get_join_ver(&DevCtx->MsgBuf, 0U, OutTransId);
}

static brcm_status_t WlanExecEscanWithNegotiation(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ const brcm_scan_params_t *ScanParams,
    _In_ uint16_t SyncId,
    _Out_ int16_t *OutFwStatus)
{
    *OutFwStatus = 0;

    uint8_t order[5];
    size_t count = 0U;

    if (DevCtx->NegotiatedScanVer >= BRCM_ESCAN_REQ_VERSION_V1 &&
        DevCtx->NegotiatedScanVer <= BRCM_ESCAN_REQ_VERSION_V4) {
        order[count++] = DevCtx->NegotiatedScanVer;
    }

    static const uint8_t kOrder4388[4] = {
        BRCM_ESCAN_REQ_VERSION_V4,
        BRCM_ESCAN_REQ_VERSION_V3,
        BRCM_ESCAN_REQ_VERSION_V2,
        BRCM_ESCAN_REQ_VERSION_V1
    };
    static const uint8_t kOrderDefault[4] = {
        BRCM_ESCAN_REQ_VERSION_V2,
        BRCM_ESCAN_REQ_VERSION_V3,
        BRCM_ESCAN_REQ_VERSION_V4,
        BRCM_ESCAN_REQ_VERSION_V1
    };
    const uint8_t *fallback = (DevCtx->BrcmDev.chip_id == BRCM_CHIP_ID_4388)
                                  ? kOrder4388
                                  : kOrderDefault;
    for (size_t i = 0U; i < 4U; i++) {
        BOOLEAN seen = FALSE;
        for (size_t j = 0U; j < count; j++) {
            if (order[j] == fallback[i]) {
                seen = TRUE;
                break;
            }
        }
        if (!seen && count < ARRAYSIZE(order)) {
            order[count++] = fallback[i];
        }
    }

    brcm_scan_params_t effectiveScan;
    RtlCopyMemory(&effectiveScan, ScanParams, sizeof(effectiveScan));

    BOOLEAN isConnected = FALSE;
    WdfSpinLockAcquire(DevCtx->HwLock);
    isConnected = DevCtx->Connected;
    WdfSpinLockRelease(DevCtx->HwLock);
    if (isConnected) {
        /* Force split-channel connected scan timing (home=60, active=25, passive=60, nprobes=1)
         * so mid-game background scans never block home-channel traffic for 200-600 ms. */
        brcm_scan_apply_connected_limits(&effectiveScan);
    }

    brcm_status_t st = BRCM_ERR_HW_FAULT;
    int16_t fwSt = 0;
    for (size_t i = 0U; i < count; i++) {
        WLAN_ESCAN_ARG escanArg;
        escanArg.Params  = &effectiveScan;
        escanArg.SyncId  = SyncId;
        escanArg.ScanVer = order[i];
        st = WlanExecIoctlSync(DevCtx, WlanSubmitEscan, &escanArg,
                               APPLE_WLAN_SYNC_IOCTL_MS, &fwSt,
                               NULL, 0U, NULL);
        if (st == BRCM_OK && fwSt == 0) {
            DevCtx->NegotiatedScanVer = order[i];
            break;
        }
        if (st != BRCM_OK ||
            (fwSt != BRCM_BCME_VERSION && fwSt != BRCM_BCME_BADLEN)) {
            break;
        }
    }

    *OutFwStatus = fwSt;
    return st;
}

static brcm_status_t WlanSubmitJoinOp(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_JOIN_OP_ARG *arg = (const WLAN_JOIN_OP_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Params == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_join_op(&DevCtx->MsgBuf, arg->Params, arg->OpKind, OutTransId);
}

static brcm_status_t WlanSubmitDisassocEx(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_DISASSOC_ARG *arg = (const WLAN_DISASSOC_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg != NULL && arg->Bssid != NULL && WlanDiagHasNonZeroMac(arg->Bssid)) {
        return brcm_msgbuf_cmd_disassoc_ex(&DevCtx->MsgBuf, 0U, arg->Bssid, arg->Reason, OutTransId);
    }
    return brcm_msgbuf_cmd_disconnect(&DevCtx->MsgBuf, 0U, OutTransId);
}

static brcm_status_t WlanSubmitSetWsecKey(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const brcm_wsec_key_t *key = (const brcm_wsec_key_t *)Ctx;
    *OutTransId = 0U;
    if (key == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_set_wsec_key(&DevCtx->MsgBuf, 0U, key, OutTransId);
}

static brcm_status_t WlanSubmitDeleteWsecKey(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const brcm_wsec_key_t *key = (const brcm_wsec_key_t *)Ctx;
    *OutTransId = 0U;
    if (key == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_delete_wsec_key(&DevCtx->MsgBuf,
                                       0U,
                                       key->key_index,
                                       key->is_pairwise ? key->peer_mac : NULL,
                                       OutTransId);
}

typedef struct _WLAN_MGMT_TX_ARG {
    const uint8_t *Bssid;
    uint16_t       Chanspec;
    uint32_t       DwellMs;
    const uint8_t *Frame;
    size_t         FrameLen;
} WLAN_MGMT_TX_ARG;

static brcm_status_t WlanSubmitMgmtTx(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_MGMT_TX_ARG *arg = (const WLAN_MGMT_TX_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Bssid == NULL || arg->Frame == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_mgmt_tx(&DevCtx->MsgBuf, 0U, arg->Bssid, arg->Chanspec,
                                   arg->DwellMs, arg->Frame, arg->FrameLen, OutTransId);
}

typedef struct _WLAN_EXT_AUTH_ST_ARG {
    const uint8_t *Bssid;
    uint16_t       StatusCode;
    const uint8_t *PmkidOpt;
} WLAN_EXT_AUTH_ST_ARG;

static brcm_status_t WlanSubmitExtAuthStatus(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const WLAN_EXT_AUTH_ST_ARG *arg = (const WLAN_EXT_AUTH_ST_ARG *)Ctx;
    *OutTransId = 0U;
    if (arg == NULL || arg->Bssid == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_ext_auth_status(&DevCtx->MsgBuf, 0U, arg->Bssid,
                                           arg->StatusCode, arg->PmkidOpt, OutTransId);
}

static brcm_status_t WlanSubmitReassoc(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const brcm_connect_params_t *conn = (const brcm_connect_params_t *)Ctx;
    *OutTransId = 0U;
    if (conn == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_reassoc(&DevCtx->MsgBuf, conn, OutTransId);
}

static brcm_status_t WlanSubmitRawIoctlU32Pair(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *arg = (const uint32_t *)Ctx; /* [0]=cmd, [1]=val0, [2]=val1 */
    *OutTransId = 0U;
    if (arg == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint8_t body[8];
    body[0] = (uint8_t)(arg[1] & 0xFFU);
    body[1] = (uint8_t)((arg[1] >> 8) & 0xFFU);
    body[2] = (uint8_t)((arg[1] >> 16) & 0xFFU);
    body[3] = (uint8_t)((arg[1] >> 24) & 0xFFU);
    body[4] = (uint8_t)(arg[2] & 0xFFU);
    body[5] = (uint8_t)((arg[2] >> 8) & 0xFFU);
    body[6] = (uint8_t)((arg[2] >> 16) & 0xFFU);
    body[7] = (uint8_t)((arg[2] >> 24) & 0xFFU);
    return brcm_msgbuf_ioctl_submit(&DevCtx->MsgBuf, 0U, arg[0], true,
                                    body, sizeof(body), OutTransId, NULL);
}

static brcm_status_t WlanSubmitRawIoctlU32(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *arg = (const uint32_t *)Ctx; /* [0]=cmd, [1]=val */
    *OutTransId = 0U;
    if (arg == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    uint8_t body[4];
    body[0] = (uint8_t)(arg[1] & 0xFFU);
    body[1] = (uint8_t)((arg[1] >> 8) & 0xFFU);
    body[2] = (uint8_t)((arg[1] >> 16) & 0xFFU);
    body[3] = (uint8_t)((arg[1] >> 24) & 0xFFU);
    return brcm_msgbuf_ioctl_submit(&DevCtx->MsgBuf, 0U, arg[0], true,
                                    body, sizeof(body), OutTransId, NULL);
}

static brcm_status_t WlanSubmitSendApAssocResp(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const brcm_ap_assoc_resp_t *resp = (const brcm_ap_assoc_resp_t *)Ctx;
    *OutTransId = 0U;
    if (resp == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_send_ap_assoc_resp(&DevCtx->MsgBuf, 0U, resp, OutTransId);
}

static brcm_status_t WlanSubmitSendActionFrame(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const brcm_action_frame_params_t *af = (const brcm_action_frame_params_t *)Ctx;
    *OutTransId = 0U;
    if (af == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_send_action_frame(&DevCtx->MsgBuf, 0U, af, OutTransId);
}

static brcm_status_t WlanSubmitWolAddPattern(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const brcm_wol_pattern_t *pat = (const brcm_wol_pattern_t *)Ctx;
    *OutTransId = 0U;
    if (pat == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_wowl_add_pattern(&DevCtx->MsgBuf, 0U, pat, OutTransId);
}

static brcm_status_t WlanSubmitWolRemovePattern(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_opt_ const VOID *Ctx,
    _Out_ uint16_t *OutTransId)
{
    const uint32_t *id = (const uint32_t *)Ctx;
    *OutTransId = 0U;
    if (id == NULL) {
        return BRCM_ERR_INVALID_ARG;
    }
    return brcm_msgbuf_cmd_wowl_remove_pattern(&DevCtx->MsgBuf, 0U, *id, OutTransId);
}

static brcm_status_t WlanSyncIovarSetU32(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_z_ const char *Name,
    _In_ uint32_t Value,
    _In_ ULONG TimeoutMs,
    _Out_opt_ int16_t *OutFwStatus)
{
    WLAN_IOVAR_U32_ARG arg;
    arg.Name  = Name;
    arg.Value = Value;
    return WlanExecIoctlSync(DevCtx, WlanSubmitIovarU32, &arg, TimeoutMs, OutFwStatus, NULL, 0U, NULL);
}

static brcm_status_t WlanSyncIovarSetBlob(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_z_ const char *Name,
    _In_reads_bytes_opt_(DataLen) const VOID *Data,
    _In_ size_t DataLen,
    _In_ ULONG TimeoutMs,
    _Out_opt_ int16_t *OutFwStatus)
{
    WLAN_IOVAR_BLOB_ARG arg;
    arg.Name    = Name;
    arg.Data    = Data;
    arg.DataLen = DataLen;
    return WlanExecIoctlSync(DevCtx, WlanSubmitIovarBlob, &arg, TimeoutMs, OutFwStatus, NULL, 0U, NULL);
}

static brcm_status_t WlanSyncIovarGet(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_z_ const char *Name,
    _In_ size_t MinRespBytes,
    _In_ ULONG TimeoutMs,
    _Out_opt_ int16_t *OutFwStatus,
    _Out_writes_bytes_opt_(RespCap) PUCHAR OutRespBuf,
    _In_ SIZE_T RespCap,
    _Out_opt_ uint16_t *OutRespLen)
{
    WLAN_IOVAR_GET_ARG arg;
    arg.Name         = Name;
    arg.MinRespBytes = MinRespBytes;
    return WlanExecIoctlSync(DevCtx, WlanSubmitIovarGet, &arg, TimeoutMs,
                             OutFwStatus, OutRespBuf, RespCap, OutRespLen);
}

/*
 * Query Broadcom FullMAC association metadata & verbatim AssocReq/AssocResp IEs
 * ("assoc_info", "assoc_req_ies", "assoc_resp_ies", matching Linux brcmf_get_assoc_ies()).
 * Runs at PASSIVE_LEVEL inside WorkDrainMutex before WDI_INDICATION_ASSOCIATION_RESULT.
 */
static VOID WlanQueryAssocIesPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !DevCtx->FwReady || !DevCtx->MsgBuf.initialized || DevCtx->DeviceQuiesced) {
        return;
    }

    int16_t fwSt = 0;
    uint16_t respLen = 0U;
    brcm_assoc_info_t info;
    RtlZeroMemory(&info, sizeof(info));

    /* 1. Query "assoc_info" (wl_assoc_info_t: req_len, resp_len, flags, req/resp fixed hdrs) */
    UCHAR infoBuf[64];
    RtlZeroMemory(infoBuf, sizeof(infoBuf));
    brcm_status_t st = WlanSyncIovarGet(DevCtx, "assoc_info", sizeof(infoBuf),
                                        APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt,
                                        infoBuf, sizeof(infoBuf), &respLen);
    if (st == BRCM_OK && fwSt == 0 && respLen >= 8U) {
        if (brcm_msgbuf_parse_assoc_info(infoBuf, (size_t)respLen, &info) == BRCM_OK &&
            info.valid) {
            WdfSpinLockAcquire(DevCtx->HwLock);
            DevCtx->AssocInfo     = info;
            DevCtx->HaveAssocInfo = TRUE;
            WdfSpinLockRelease(DevCtx->HwLock);
        }
    }

    UINT16 haveReqLen = 0U;
    UINT16 haveRespLen = 0U;
    BOOLEAN isSecure = FALSE;
    WdfSpinLockAcquire(DevCtx->HwLock);
    haveReqLen  = DevCtx->AssocReqIesLen;
    haveRespLen = DevCtx->AssocRespIesLen;
    isSecure    = (DevCtx->TargetAuthAlgo != BRCM_WDI_AUTH_OPEN ||
                   DevCtx->TargetCipherAlgo != BRCM_WDI_CIPHER_NONE)
                      ? TRUE
                      : FALSE;
    WdfSpinLockRelease(DevCtx->HwLock);

    /* 2. Query "assoc_req_ies" if BRCM_EV_ASSOC_REQ_IE did not already populate it */
    if (haveReqLen == 0U) {
        size_t reqQueryBytes = 512U;
        if (info.valid && info.req_raw_len > 0U) {
            reqQueryBytes = (info.req_raw_len > BRCM_BSS_MAX_IE_BYTES)
                                ? BRCM_BSS_MAX_IE_BYTES
                                : (size_t)info.req_raw_len;
            if (reqQueryBytes < 256U) {
                reqQueryBytes = 256U;
            }
        }
        RtlZeroMemory(DevCtx->AssocQueryScratch, sizeof(DevCtx->AssocQueryScratch));
        fwSt    = 0;
        respLen = 0U;
        st = WlanSyncIovarGet(DevCtx, "assoc_req_ies", reqQueryBytes,
                              APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt,
                              DevCtx->AssocQueryScratch, sizeof(DevCtx->AssocQueryScratch),
                              &respLen);
        if (st == BRCM_OK && fwSt == 0 && respLen >= 2U) {
            size_t hintLen = (info.valid && info.req_raw_len > 0U)
                                 ? (size_t)info.req_raw_len
                                 : (size_t)respLen;
            size_t trimmed = brcm_msgbuf_trim_assoc_ies(DevCtx->AssocQueryScratch,
                                                        (size_t)respLen,
                                                        hintLen,
                                                        false);
            if (trimmed > 0U && trimmed <= sizeof(DevCtx->AssocReqIes)) {
                WdfSpinLockAcquire(DevCtx->HwLock);
                RtlCopyMemory(DevCtx->AssocReqIes, DevCtx->AssocQueryScratch, trimmed);
                DevCtx->AssocReqIesLen = (UINT16)trimmed;
                haveReqLen = (UINT16)trimmed;
                WdfSpinLockRelease(DevCtx->HwLock);
            }
        }
    }

    /* 3. Query "assoc_resp_ies" if BRCM_EV_ASSOC_RESP_IE did not already populate it */
    if (haveRespLen == 0U) {
        size_t respQueryBytes = 512U;
        if (info.valid && info.resp_raw_len > 0U) {
            respQueryBytes = (info.resp_raw_len > BRCM_BSS_MAX_IE_BYTES)
                                 ? BRCM_BSS_MAX_IE_BYTES
                                 : (size_t)info.resp_raw_len;
            if (respQueryBytes < 256U) {
                respQueryBytes = 256U;
            }
        }
        RtlZeroMemory(DevCtx->AssocQueryScratch, sizeof(DevCtx->AssocQueryScratch));
        fwSt    = 0;
        respLen = 0U;
        st = WlanSyncIovarGet(DevCtx, "assoc_resp_ies", respQueryBytes,
                              APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt,
                              DevCtx->AssocQueryScratch, sizeof(DevCtx->AssocQueryScratch),
                              &respLen);
        if (st == BRCM_OK && fwSt == 0 && respLen >= 2U) {
            size_t hintLen = (info.valid && info.resp_raw_len > 0U)
                                 ? (size_t)info.resp_raw_len
                                 : (size_t)respLen;
            size_t trimmed = brcm_msgbuf_trim_assoc_ies(DevCtx->AssocQueryScratch,
                                                        (size_t)respLen,
                                                        hintLen,
                                                        true);
            if (trimmed > 0U && trimmed <= sizeof(DevCtx->AssocRespIes)) {
                WdfSpinLockAcquire(DevCtx->HwLock);
                RtlCopyMemory(DevCtx->AssocRespIes, DevCtx->AssocQueryScratch, trimmed);
                DevCtx->AssocRespIesLen = (UINT16)trimmed;
                haveRespLen = (UINT16)trimmed;
                WdfSpinLockRelease(DevCtx->HwLock);
            }
        }
    }

    WdfSpinLockAcquire(DevCtx->HwLock);
    if (haveReqLen > 0U) {
        DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_ASSOC_IES;
    }
    if (isSecure) {
        DevCtx->LastSecAssocReqIeLen  = (ULONG)haveReqLen;
        DevCtx->LastSecAssocRespIeLen = (ULONG)haveRespLen;
    }
    WdfSpinLockRelease(DevCtx->HwLock);
}

static brcm_status_t WlanSyncSetRadioState(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN RadioOn)
{
    int16_t fwSt = 0;
    brcm_status_t st;

    if (RadioOn) {
        /* Strictly serialized: mpc=0 -> wait -> WLC_UP -> wait -> event_msgs -> wait */
        (void)WlanSyncIovarSetU32(DevCtx, "mpc", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
        st = WlanExecIoctlSync(DevCtx, WlanSubmitSetWlcUp, NULL, 1000U, &fwSt, NULL, 0U, NULL);
        if (st == BRCM_OK) {
            WlanSyncEnableEvents(DevCtx, APPLE_WLAN_STARTUP_IOCTL_MS);
            WdfSpinLockAcquire(DevCtx->HwLock);
            DevCtx->RadioOn        = TRUE;
            DevCtx->RadioBroughtUp = TRUE;
            WdfSpinLockRelease(DevCtx->HwLock);
        }
        return st;
    }

    /* Radio OFF: WLC_DOWN -> wait -> mpc=1 -> wait */
    st = WlanExecIoctlSync(DevCtx, WlanSubmitSetWlcDown, NULL, 1000U, &fwSt, NULL, 0U, NULL);
    (void)WlanSyncIovarSetU32(DevCtx, "mpc", 1U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
    WdfSpinLockAcquire(DevCtx->HwLock);
    DevCtx->RadioOn        = FALSE;
    DevCtx->RadioBroughtUp = FALSE;
    WdfSpinLockRelease(DevCtx->HwLock);
    return st;
}

static VOID WlanLoadConfigurablePolicies(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFKEY regKey = WDF_NO_HANDLE;
    NTSTATUS st = WdfDeviceOpenRegistryKey(DevCtx->WdfDevice,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_QUERY_VALUE,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &regKey);
    if (!NT_SUCCESS(st) || regKey == WDF_NO_HANDLE) {
        return;
    }

    ULONG val = 0UL;
    DECLARE_CONST_UNICODE_STRING(uRoamOff, L"RoamOff");
    if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uRoamOff, &val))) {
        DevCtx->RoamPolicy.roam_off = (val != 0UL) ? true : false;
    }

    DECLARE_CONST_UNICODE_STRING(uRoamTrig, L"RoamTriggerDbm");
    if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uRoamTrig, &val))) {
        LONG trig = (LONG)val;
        if (trig <= -40 && trig >= -95) {
            DevCtx->RoamPolicy.roam_trigger_dbm = (int32_t)trig;
        }
    }

    DECLARE_CONST_UNICODE_STRING(uRoamDelta, L"RoamDeltaDb");
    if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uRoamDelta, &val)) &&
        val >= 3UL && val <= 40UL) {
        DevCtx->RoamPolicy.roam_delta_db = (uint32_t)val;
    }

    DECLARE_CONST_UNICODE_STRING(uS0ixRetain, L"EnableS0ixRetention");
    if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uS0ixRetain, &val))) {
        DevCtx->S0ixRetentionEnabled = (val != 0UL) ? TRUE : FALSE;
    }

    DevCtx->PowerSaveMode = BRCM_PM_OFF;
    DECLARE_CONST_UNICODE_STRING(uPowerSave, L"PowerSaveMode");
    if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uPowerSave, &val)) &&
        val <= BRCM_PM_FAST) {
        DevCtx->PowerSaveMode = (UINT32)val;
    }

    DevCtx->DiagRegistryEnabled = FALSE;
    DECLARE_CONST_UNICODE_STRING(uDiagReg, L"EnableDiagRegistry");
    if (NT_SUCCESS(WdfRegistryQueryULong(regKey, &uDiagReg, &val))) {
        DevCtx->DiagRegistryEnabled = (val != 0UL) ? TRUE : FALSE;
    }

    WdfRegistryClose(regKey);
}

static VOID WlanApplyPowerSaveModeSync(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT32 PmMode)
{
    int16_t fwSt = 0;
    uint32_t clamped = (PmMode <= BRCM_PM_FAST) ? PmMode : BRCM_PM_OFF;
    if (clamped == BRCM_PM_OFF) {
        (void)WlanSyncIovarSetU32(DevCtx, "mpc", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
    }
    brcm_status_t pmSt = WlanExecIoctlSync(DevCtx, WlanSubmitSetPm, &clamped,
                                           APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt,
                                           NULL, 0U, NULL);
    if (pmSt != BRCM_OK || fwSt != 0) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
                   "AppleWlanBt: WLC_SET_PM(%u) st=%d fw=%d\n",
                   (unsigned)clamped, (int)pmSt, (int)fwSt);
    }
}

static VOID WlanApplyRoamPolicySync(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    int16_t fwSt = 0;
    (void)WlanSyncIovarSetU32(DevCtx,
                              "roam_off",
                              DevCtx->RoamPolicy.roam_off ? 1U : 0U,
                              APPLE_WLAN_STARTUP_IOCTL_MS,
                              &fwSt);
    if (!DevCtx->RoamPolicy.roam_off) {
        uint32_t trigArg[3] = {
            BRCM_WLC_SET_ROAM_TRIGGER,
            (uint32_t)DevCtx->RoamPolicy.roam_trigger_dbm,
            0U
        };
        uint32_t deltaArg[3] = {
            BRCM_WLC_SET_ROAM_DELTA,
            (DevCtx->RoamPolicy.roam_delta_db != 0U) ? DevCtx->RoamPolicy.roam_delta_db : 10U,
            0U
        };
        (void)WlanExecIoctlSync(DevCtx, WlanSubmitRawIoctlU32Pair, trigArg,
                                APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
        (void)WlanExecIoctlSync(DevCtx, WlanSubmitRawIoctlU32Pair, deltaArg,
                                APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
    }
}

/* Strictly 1-IOCTL-at-a-time post-init firmware configuration (shared by PrepareHardware & D0Entry). */
static VOID WlanConfigureFirmwareAfterInit(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    int16_t fwSt = 0;
    uint32_t infraOn = 1U;
    WLAN_BW_CAP_ARG bw5g;
    bw5g.Band = BRCM_BAND_5G;
    bw5g.Mask = BRCM_BW_CAP_ALL_160MHZ;

    WlanLoadConfigurablePolicies(DevCtx);

    WlanSyncEnableEvents(DevCtx, APPLE_WLAN_STARTUP_IOCTL_MS);
    (void)WlanSyncIovarSetU32(DevCtx, "mpc", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
    WlanApplyPowerSaveModeSync(DevCtx, DevCtx->PowerSaveMode);
    (void)WlanExecIoctlSync(DevCtx, WlanSubmitSetInfra, &infraOn,
                            APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
    WlanApplyRoamPolicySync(DevCtx);
    (void)WlanSyncIovarSetU32(DevCtx, "he", 1U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
    (void)WlanExecIoctlSync(DevCtx, WlanSubmitSetBwCap, &bw5g,
                            APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);

    /* Enable 6 GHz 160 MHz capability on Wi-Fi 6E chips (BCM4387 C2 & BCM4388);
     * skip on dual-band BCM4378 to avoid BCME_BADBAND (-11) noise on startup. */
    if (DevCtx->BrcmDev.chip_id == BRCM_CHIP_ID_4388 ||
        DevCtx->BrcmDev.chip_id == BRCM_CHIP_ID_4387) {
        WLAN_BW_CAP_ARG bw6g;
        bw6g.Band = BRCM_BAND_6G;
        bw6g.Mask = BRCM_BW_CAP_ALL_160MHZ;
        (void)WlanExecIoctlSync(DevCtx, WlanSubmitSetBwCap, &bw6g,
                                APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
    }

    (void)WlanSyncIovarSetU32(DevCtx, "ampdu", 1U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
    (void)WlanSyncIovarSetU32(DevCtx, "ampdu_ba_wsize", 64U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
    (void)WlanSyncIovarSetU32(DevCtx, "amsdu", 1U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);

    /* Configure WLAN+BT 2.4 GHz coexistence (TDM/PTA). Safely ignore unsupported
     * status so boot never breaks on firmware builds without runtime btc iovars. */
    {
        int16_t btcFwSt = 0;
        brcm_status_t btcSt = WlanSyncIovarSetU32(DevCtx, "btc_mode", 1U,
                                                  APPLE_WLAN_STARTUP_IOCTL_MS, &btcFwSt);
        if (btcSt == BRCM_OK && btcFwSt == 0) {
            uint8_t btcFlagsPair[8];
            brcm_put_le32(btcFlagsPair + 0U, 0U);
            brcm_put_le32(btcFlagsPair + 4U, 0x00000001U);
            int16_t flgFwSt = 0;
            brcm_status_t flgSt = WlanSyncIovarSetBlob(DevCtx, "btc_flags",
                                                       btcFlagsPair, sizeof(btcFlagsPair),
                                                       APPLE_WLAN_STARTUP_IOCTL_MS, &flgFwSt);
            if (flgSt != BRCM_OK || flgFwSt != 0) {
                (void)WlanSyncIovarSetU32(DevCtx, "btc_flags", 0x00000001U,
                                          APPLE_WLAN_STARTUP_IOCTL_MS, &flgFwSt);
            }
        } else {
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
                       "AppleWlanBt: btc_mode=1 optional/unsupported (st=%d fw=%d)\n",
                       (int)btcSt, (int)btcFwSt);
        }
    }

    /* Negotiate firmware "join_ver" IOVAR (default 0 = 70B ext_join v0, as used by Apple M2
     * BCM4387 20.96.31.0.8.7.148; upgrade to 1 or 2 if firmware explicitly reports it). */
    DevCtx->NegotiatedJoinVer = 0U;
    DevCtx->JoinVerRaw = 0U;
    {
        UCHAR joinVerResp[16];
        uint16_t joinVerRespLen = 0U;
        int16_t joinVerFwSt = 0;
        RtlZeroMemory(joinVerResp, sizeof(joinVerResp));
        brcm_status_t jvSt = WlanExecIoctlSync(DevCtx,
                                               WlanSubmitGetJoinVer,
                                               NULL,
                                               APPLE_WLAN_STARTUP_IOCTL_MS,
                                               &joinVerFwSt,
                                               joinVerResp,
                                               sizeof(joinVerResp),
                                               &joinVerRespLen);
        if (jvSt == BRCM_OK) {
            DevCtx->JoinVerRaw = (joinVerFwSt != 0)
                                     ? (ULONG)(LONG)joinVerFwSt
                                     : ((((ULONG)joinVerRespLen & 0xFFU) << 24) |
                                        (((ULONG)joinVerResp[4]) << 16) |
                                        (((ULONG)joinVerResp[2]) << 8) |
                                        ((ULONG)joinVerResp[0]));
            DevCtx->NegotiatedJoinVer = brcm_msgbuf_parse_join_ver(joinVerFwSt,
                                                                   joinVerResp,
                                                                   (size_t)joinVerRespLen);
        }
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
                   "AppleWlanBt: join_ver query st=%d fw=%d len=%u -> NegotiatedJoinVer=%u\n",
                   (int)jvSt, (int)joinVerFwSt, (unsigned)joinVerRespLen,
                   (unsigned)DevCtx->NegotiatedJoinVer);
    }

    /* Negotiate firmware "scan_ver" IOVAR (1..4; BCM4388C2 FW 23.10 requires v3/v4). */
    DevCtx->NegotiatedScanVer = 0U;
    DevCtx->ScanVerRaw = 0U;
    {
        UCHAR scanVerResp[16];
        uint16_t scanVerRespLen = 0U;
        int16_t scanVerFwSt = 0;
        RtlZeroMemory(scanVerResp, sizeof(scanVerResp));
        brcm_status_t svSt = WlanExecIoctlSync(DevCtx,
                                               WlanSubmitGetScanVer,
                                               NULL,
                                               APPLE_WLAN_STARTUP_IOCTL_MS,
                                               &scanVerFwSt,
                                               scanVerResp,
                                               sizeof(scanVerResp),
                                               &scanVerRespLen);
        if (svSt == BRCM_OK) {
            DevCtx->ScanVerRaw = (scanVerFwSt != 0)
                                     ? (ULONG)(LONG)scanVerFwSt
                                     : ((((ULONG)scanVerRespLen & 0xFFU) << 24) |
                                        (((ULONG)scanVerResp[4]) << 16) |
                                        (((ULONG)scanVerResp[2]) << 8) |
                                        ((ULONG)scanVerResp[0]));
            DevCtx->NegotiatedScanVer = brcm_msgbuf_parse_scan_ver(scanVerFwSt,
                                                                   scanVerResp,
                                                                   (size_t)scanVerRespLen);
        }
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
                   "AppleWlanBt: scan_ver query st=%d fw=%d len=%u -> NegotiatedScanVer=%u\n",
                   (int)svSt, (int)scanVerFwSt, (unsigned)scanVerRespLen,
                   (unsigned)DevCtx->NegotiatedScanVer);
    }
}

static BOOLEAN WlanEnsureTxFlowRingSyncPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    (void)KeWaitForSingleObject(&DevCtx->IoctlMutex, Executive, KernelMode, FALSE, NULL);

    if (!DevCtx->FwReady || !DevCtx->MsgBuf.initialized || DevCtx->DeviceQuiesced ||
        !DevCtx->Connected) {
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        return FALSE;
    }

    uint16_t flowId = 0U;
    BOOLEAN alreadyReady = FALSE;

    WdfSpinLockAcquire(DevCtx->HwLock);
    WlanDrainControlCompletionsLocked(DevCtx, 0U, NULL);
    if (DevCtx->ActiveTxFlowId != 0U &&
        brcm_msgbuf_flowring_is_created(&DevCtx->MsgBuf, DevCtx->ActiveTxFlowId)) {
        flowId = DevCtx->ActiveTxFlowId;
        alreadyReady = TRUE;
    } else {
        KeClearEvent(&DevCtx->FlowRingEvent);
        WlanEnsureTxFlowRingLocked(DevCtx);
        flowId = DevCtx->ActiveTxFlowId;
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    if (alreadyReady) {
        DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_FLOWRING_OK;
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        return TRUE;
    }

    if (flowId == 0U) {
        (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
        return FALSE;
    }

    BOOLEAN created = FALSE;
    ULONGLONG deadlineTicks = KeQueryInterruptTime() +
                              ((ULONGLONG)APPLE_WLAN_FLOWRING_WAIT_MS * 10000ULL);
    for (;;) {
        if (DevCtx->DeviceQuiesced || !DevCtx->FwReady || !DevCtx->MsgBuf.initialized ||
            !DevCtx->Connected) {
            break;
        }

        WdfSpinLockAcquire(DevCtx->HwLock);
        WlanDrainControlCompletionsLocked(DevCtx, 0U, NULL);
        if (brcm_msgbuf_flowring_is_created(&DevCtx->MsgBuf, flowId)) {
            created = TRUE;
        }
        WdfSpinLockRelease(DevCtx->HwLock);

        if (created || KeQueryInterruptTime() >= deadlineTicks) {
            break;
        }

        LARGE_INTEGER slice;
        slice.QuadPart = -50000LL; /* 5 ms slice; woken immediately by MSI DPC on 0x04 */
        (void)KeWaitForSingleObject(&DevCtx->FlowRingEvent,
                                    Executive,
                                    KernelMode,
                                    FALSE,
                                    &slice);
    }

    if (created) {
        DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_FLOWRING_OK;
    }
    (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);

    if (created) {
        WlanNotifyAllTxQueues(DevCtx);
    }
    return created;
}

static VOID WlanTeardownTxFlowRingSyncPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ ULONG MaxWaitMs)
{
    if (DevCtx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    (void)KeWaitForSingleObject(&DevCtx->IoctlMutex, Executive, KernelMode, FALSE, NULL);

    uint16_t flowId = 0U;
    BOOLEAN waiting = FALSE;

    WdfSpinLockAcquire(DevCtx->HwLock);
    WlanReapTxCompletionsLocked(DevCtx);
    WlanDrainControlCompletionsLocked(DevCtx, 0U, NULL);
    if (DevCtx->ActiveTxFlowId != 0U) {
        flowId = DevCtx->ActiveTxFlowId;
        DevCtx->ActiveTxFlowId = 0U;
        if (DevCtx->MsgBuf.initialized) {
            KeClearEvent(&DevCtx->FlowRingEvent);
            brcm_status_t dst = brcm_msgbuf_flowring_delete(&DevCtx->MsgBuf, flowId);
            if ((dst == BRCM_OK || dst == BRCM_ERR_INVALID_ARG) &&
                brcm_msgbuf_flowring_is_delete_pending(&DevCtx->MsgBuf, flowId)) {
                DevCtx->DeletingTxFlowId = flowId;
                waiting = TRUE;
            } else {
                brcm_msgbuf_flowring_force_clear(&DevCtx->MsgBuf, flowId);
            }
        }
    } else if (DevCtx->DeletingTxFlowId != 0U && DevCtx->MsgBuf.initialized &&
               brcm_msgbuf_flowring_is_delete_pending(&DevCtx->MsgBuf, DevCtx->DeletingTxFlowId)) {
        flowId = DevCtx->DeletingTxFlowId;
        KeClearEvent(&DevCtx->FlowRingEvent);
        waiting = TRUE;
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    if (waiting && flowId != 0U) {
        ULONG waitMs = (MaxWaitMs > 0U) ? MaxWaitMs : APPLE_WLAN_FLOWRING_DELETE_WAIT_MS;
        ULONGLONG deadlineTicks = KeQueryInterruptTime() + ((ULONGLONG)waitMs * 10000ULL);
        for (;;) {
            BOOLEAN stillPending = FALSE;
            WdfSpinLockAcquire(DevCtx->HwLock);
            WlanReapTxCompletionsLocked(DevCtx);
            WlanDrainControlCompletionsLocked(DevCtx, 0U, NULL);
            stillPending = (DevCtx->MsgBuf.initialized &&
                            brcm_msgbuf_flowring_is_delete_pending(&DevCtx->MsgBuf, flowId))
                               ? TRUE
                               : FALSE;
            if (!stillPending && DevCtx->DeletingTxFlowId == flowId) {
                DevCtx->DeletingTxFlowId = 0U;
            }
            WdfSpinLockRelease(DevCtx->HwLock);

            if (!stillPending || KeQueryInterruptTime() >= deadlineTicks) {
                break;
            }

            LARGE_INTEGER slice;
            slice.QuadPart = -50000LL; /* 5 ms slice; woken immediately by DPC on 0x06 */
            (void)KeWaitForSingleObject(&DevCtx->FlowRingEvent,
                                        Executive,
                                        KernelMode,
                                        FALSE,
                                        &slice);
        }

        BOOLEAN deleteAcked = TRUE;
        WdfSpinLockAcquire(DevCtx->HwLock);
        if (DevCtx->MsgBuf.initialized &&
            brcm_msgbuf_flowring_is_delete_pending(&DevCtx->MsgBuf, flowId)) {
            /* Timed out waiting for FLOW_RING_DELETE_C (0x06): hardware may still
             * DMA-read FlowRing descriptors and TxSlab bounce buffers! Keep the
             * FlowRing delete_pending and TxSlotBusy[] locked until ACK or chip reset. */
            deleteAcked = FALSE;
        } else if (DevCtx->DeletingTxFlowId == flowId) {
            DevCtx->DeletingTxFlowId = 0U;
        }
        WlanReapTxCompletionsLocked(DevCtx);
        if (deleteAcked) {
            /* Firmware ACKed FLOW_RING_DELETE_C (0x06): safe to reclaim any remaining
             * in-flight TX bounce slots whose TX_STATUS firmware flushed during delete. */
            for (UINT32 s = 0U; s < APPLE_WLAN_TX_POOL_COUNT; s++) {
                if (DevCtx->TxSlotBusy[s]) {
                    PAPPLE_WLAN_QUEUE_CONTEXT owner = DevCtx->TxSlotOwner[s];
                    DevCtx->TxSlotBusy[s]  = FALSE;
                    DevCtx->TxSlotOwner[s] = NULL;
                    if (owner != NULL) {
                        owner->ReadyToComplete++;
                    }
                }
            }
        }
        WdfSpinLockRelease(DevCtx->HwLock);
    }

    (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);
    WlanNotifyAllTxQueues(DevCtx);
}

C_ASSERT(sizeof(NET_EUI48_ADDRESS) == 6U);

static VOID WlanAddWifiPeerPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_reads_(6) const UCHAR PeerMac[6])
{
    if (DevCtx == NULL || DevCtx->NetAdapter == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || !WlanDiagHasNonZeroMac(PeerMac)) {
        return;
    }

    if (DevCtx->PeerAdded) {
        if (RtlCompareMemory(DevCtx->AddedPeerMac, PeerMac, 6U) == 6U) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_PEER_ADDED;
            return;
        }
        WlanRemoveWifiPeerPassive(DevCtx);
    }

    NET_EUI48_ADDRESS peerAddr;
    RtlCopyMemory(&peerAddr, PeerMac, sizeof(peerAddr));

    WifiAdapterAddPeer(DevCtx->NetAdapter, &peerAddr);

    WdfSpinLockAcquire(DevCtx->HwLock);
    DevCtx->PeerAdded = TRUE;
    RtlCopyMemory(DevCtx->AddedPeerMac, PeerMac, 6U);
    WdfSpinLockRelease(DevCtx->HwLock);

    DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_PEER_ADDED;
}

static VOID WlanRemoveWifiPeerPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->NetAdapter == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    UCHAR oldMac[6];
    BOOLEAN hadPeer = FALSE;
    WdfSpinLockAcquire(DevCtx->HwLock);
    hadPeer = DevCtx->PeerAdded;
    if (hadPeer) {
        RtlCopyMemory(oldMac, DevCtx->AddedPeerMac, 6U);
        DevCtx->PeerAdded = FALSE;
        RtlZeroMemory(DevCtx->AddedPeerMac, 6U);
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    if (hadPeer && WlanDiagHasNonZeroMac(oldMac)) {
        NET_EUI48_ADDRESS peerAddr;
        RtlCopyMemory(&peerAddr, oldMac, sizeof(peerAddr));
        WifiAdapterRemovePeer(DevCtx->NetAdapter, &peerAddr);
    }
}

static VOID WlanSetAdapterMediaStatePassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN Connected,
    _In_ UINT64 LinkSpeedBps)
{
    if (DevCtx == NULL || DevCtx->NetAdapter == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    NET_ADAPTER_LINK_STATE linkState;
    NET_ADAPTER_LINK_STATE_INIT(
        &linkState,
        Connected ? LinkSpeedBps : 0ULL,
        Connected ? MediaConnectStateConnected : MediaConnectStateDisconnected,
        Connected ? MediaDuplexStateFull : MediaDuplexStateUnknown,
        NetAdapterPauseFunctionTypeUnsupported,
        NetAdapterAutoNegotiationFlagNone);
    NetAdapterSetLinkState(DevCtx->NetAdapter, &linkState);
}

static VOID WlanEmitAssocResultPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT16 PortId,
    _In_reads_(6) const UCHAR Bssid[6],
    _In_reads_opt_(SsidLen) const UCHAR *Ssid,
    _In_ UINT8 SsidLen,
    _In_ UINT32 AuthAlgo,
    _In_ UINT32 CipherAlgo,
    _In_ UINT32 AssocStatus,
    _In_ UINT8 Channel)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }

    PUCHAR ieScratch = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                               3U * BRCM_BSS_MAX_IE_BYTES,
                                               APPLE_WLAN_POOL_TAG);
    PUCHAR beaconIeCopy    = (ieScratch != NULL) ? (ieScratch + 0U) : NULL;
    PUCHAR assocReqIeCopy  = (ieScratch != NULL) ? (ieScratch + BRCM_BSS_MAX_IE_BYTES) : NULL;
    PUCHAR assocRespIeCopy = (ieScratch != NULL) ? (ieScratch + (2U * BRCM_BSS_MAX_IE_BYTES)) : NULL;
    size_t beaconIeLen = 0U;
    size_t assocReqIeLen = 0U;
    size_t assocRespIeLen = 0U;
    uint16_t beaconPeriod = 100U;
    uint16_t beaconCap = 0x0401U;
    UINT8 effChannel = Channel;
    UINT8 effBand = 0U;
    brcm_wdi_assoc_ies_t assocIes;
    RtlZeroMemory(&assocIes, sizeof(assocIes));

    BOOLEAN cachedExactBssid = FALSE;
    BOOLEAN cachedFromPrev = FALSE;
    BOOLEAN cachedFound = FALSE;

    WdfSpinLockAcquire(DevCtx->HwLock);
    effBand = DevCtx->ConnectedBand;
    const brcm_bss_entry_t *cached = WlanFindCachedBssExLocked(DevCtx, Bssid, Ssid, SsidLen,
                                                               &cachedExactBssid, &cachedFromPrev);
    if (cached != NULL) {
        cachedFound = TRUE;
        if (effChannel == 0U && cached->channel != 0U) {
            effChannel = cached->channel;
        }
        if (effBand == 0U && cached->band != 0U) {
            effBand = cached->band;
        }
        if (cached->beacon_period != 0U) {
            beaconPeriod = cached->beacon_period;
        }
        if (cached->capability != 0U) {
            beaconCap = cached->capability;
        }
        if (beaconIeCopy != NULL && cached->ie_len > 0U &&
            cached->ie_len <= BRCM_BSS_MAX_IE_BYTES) {
            RtlCopyMemory(beaconIeCopy, cached->ie_data, cached->ie_len);
            beaconIeLen = cached->ie_len;
        }
    }
    if (AssocStatus == BRCM_E_STATUS_SUCCESS) {
        if (assocReqIeCopy != NULL && DevCtx->AssocReqIesLen > 0U &&
            DevCtx->AssocReqIesLen <= BRCM_BSS_MAX_IE_BYTES) {
            RtlCopyMemory(assocReqIeCopy, DevCtx->AssocReqIes, DevCtx->AssocReqIesLen);
            assocReqIeLen = DevCtx->AssocReqIesLen;
        }
        if (assocRespIeCopy != NULL && DevCtx->AssocRespIesLen > 0U &&
            DevCtx->AssocRespIesLen <= BRCM_BSS_MAX_IE_BYTES) {
            RtlCopyMemory(assocRespIeCopy, DevCtx->AssocRespIes, DevCtx->AssocRespIesLen);
            assocRespIeLen = DevCtx->AssocRespIesLen;
        }
        if (DevCtx->HaveAssocInfo) {
            assocIes.req_cap    = DevCtx->AssocInfo.req_cap;
            assocIes.req_listen = DevCtx->AssocInfo.req_listen;
            assocIes.resp_cap   = DevCtx->AssocInfo.resp_cap;
            assocIes.resp_aid   = DevCtx->AssocInfo.resp_aid;
        }
    }
    assocIes.assoc_req_ies      = (assocReqIeLen > 0U) ? assocReqIeCopy : NULL;
    assocIes.assoc_req_ies_len  = assocReqIeLen;
    assocIes.assoc_resp_ies     = (assocRespIeLen > 0U) ? assocRespIeCopy : NULL;
    assocIes.assoc_resp_ies_len = assocRespIeLen;
    assocIes.negotiated_mfp     = DevCtx->NegotiatedMfp;
    assocIes.has_negotiated_mfp = true;
    if (AuthAlgo != BRCM_WDI_AUTH_OPEN || CipherAlgo != BRCM_WDI_CIPHER_NONE) {
        RtlCopyMemory(DevCtx->LastSecConnBssid, Bssid, 6U);
        DevCtx->LastSecBcnMeta = (cachedExactBssid ? 0x80000000UL : 0UL) |
                                 (cachedFound      ? 0x40000000UL : 0UL) |
                                 (cachedFromPrev   ? 0x20000000UL : 0UL) |
                                 (((ULONG)DevCtx->NegotiatedMfp & 0x0FU) << 20) |
                                 ((ULONG)beaconIeLen & 0xFFFFUL);
        WlanFormatSecurityIesHex((beaconIeLen > 0U) ? beaconIeCopy : NULL,
                                 beaconIeLen,
                                 DevCtx->LastSecBcnRsnHex,
                                 sizeof(DevCtx->LastSecBcnRsnHex));
        WlanFormatSecurityIesHex((assocReqIeLen > 0U) ? assocReqIeCopy : NULL,
                                 assocReqIeLen,
                                 DevCtx->LastSecReqRsnHex,
                                 sizeof(DevCtx->LastSecReqRsnHex));
        WlanFormatIeTagSummary((beaconIeLen > 0U) ? beaconIeCopy : NULL,
                               beaconIeLen,
                               DevCtx->LastSecBcnTags,
                               sizeof(DevCtx->LastSecBcnTags));
        WlanFormatBytesHex((beaconIeLen > 0U) ? beaconIeCopy : NULL,
                           beaconIeLen,
                           DevCtx->LastSecBcnFullHex,
                           sizeof(DevCtx->LastSecBcnFullHex));
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    const SIZE_T assocBufCap = 4096U;
    PUCHAR assocTlvBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                 assocBufCap,
                                                 APPLE_WLAN_POOL_TAG);
    if (assocTlvBuf != NULL) {
        size_t tlvLen = 0U;
        uint32_t bandId = (effBand != 0U)
                              ? brcm_band_to_wdi_band(effBand)
                              : ((effChannel >= 36U) ? BRCM_WDI_BAND_ID_5000 : BRCM_WDI_BAND_ID_2400);
        uint32_t wdiAssocSt = (AssocStatus == BRCM_E_STATUS_SUCCESS) ? 0U : 1U;
        if (brcm_wdi_build_assoc_result_with_ies(Bssid,
                                                 Ssid,
                                                 SsidLen,
                                                 (beaconIeLen > 0U) ? beaconIeCopy : NULL,
                                                 beaconIeLen,
                                                 beaconPeriod,
                                                 beaconCap,
                                                 &assocIes,
                                                 wdiAssocSt,
                                                 AssocStatus,
                                                 AuthAlgo,
                                                 CipherAlgo,
                                                 bandId,
                                                 10U, /* WDI_PHY_TYPE_HE (802.11ax) */
                                                 assocTlvBuf,
                                                 assocBufCap,
                                                 &tlvLen) == BRCM_OK) {
            if ((AuthAlgo != BRCM_WDI_AUTH_OPEN || CipherAlgo != BRCM_WDI_CIPHER_NONE) &&
                tlvLen >= 66U) {
                /* Outer ASSOC_RESULT hdr(4) + BSSID TLV(10) + PARAMS TLV hdr(4) + params(48) */
                WdfSpinLockAcquire(DevCtx->HwLock);
                WlanFormatBytesHex(assocTlvBuf + 18U, 48U,
                                   DevCtx->LastSecAssocParamsHex,
                                   sizeof(DevCtx->LastSecAssocParamsHex));
                WdfSpinLockRelease(DevCtx->HwLock);
            }
            WlanSendWdiIndication(DevCtx,
                                  WDI_INDICATION_ASSOCIATION_RESULT,
                                  PortId,
                                  0U,
                                  NDIS_STATUS_SUCCESS,
                                  assocTlvBuf,
                                  (SIZE_T)tlvLen);
            if (AssocStatus == BRCM_E_STATUS_SUCCESS) {
                DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_ASSOC_SENT;
            }
        }
        ExFreePoolWithTag(assocTlvBuf, APPLE_WLAN_POOL_TAG);
    }

    if (ieScratch != NULL) {
        ExFreePoolWithTag(ieScratch, APPLE_WLAN_POOL_TAG);
    }
}

static VOID WlanEmitLinkStateChangePassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT16 PortId,
    _In_ BOOLEAN LinkUp,
    _In_reads_(6) const UCHAR Bssid[6],
    _In_ UINT8 Channel,
    _In_ INT16 Rssi)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }

    UCHAR localMac[6];
    UINT8 connBand = 0U;
    WdfSpinLockAcquire(DevCtx->HwLock);
    RtlCopyMemory(localMac, DevCtx->MacAddress, 6U);
    connBand = DevCtx->ConnectedBand;
    UINT32 nonce = ++DevCtx->LinkStateNonce;
    WdfSpinLockRelease(DevCtx->HwLock);

    /* Rotate link speed & quality slightly per indication so WiFiCx 26100's change-gate
     * always raises NDIS_STATUS_LINK_STATE and opens the controlled port for EAPOL/data. */
    uint32_t bandId    = (connBand != 0U)
                             ? brcm_band_to_wdi_band(connBand)
                             : ((Channel >= 36U) ? BRCM_WDI_BAND_ID_5000 : BRCM_WDI_BAND_ID_2400);
    uint32_t baseSpeed = (bandId == BRCM_WDI_BAND_ID_6000) ? 2402000U : 1201000U;
    uint32_t speedKbps = LinkUp ? (baseSpeed + (nonce & 63U)) : 0U;
    uint32_t baseQual  = (Rssi <= -95) ? 10U : ((Rssi >= -40) ? 96U
                         : (uint32_t)(((int32_t)(Rssi + 95) * 86) / 55) + 10U);
    uint32_t quality   = LinkUp ? (baseQual + (nonce & 3U)) : 0U;
    if (quality > 100U) {
        quality = 100U;
    }
    uint32_t effChan   = (Channel != 0U)
                             ? (uint32_t)Channel
                             : ((bandId == BRCM_WDI_BAND_ID_6000) ? 5U
                                : ((bandId == BRCM_WDI_BAND_ID_5000) ? 36U : 6U));
    uint32_t bwMhz     = (bandId == BRCM_WDI_BAND_ID_6000) ? 160U
                         : ((bandId == BRCM_WDI_BAND_ID_5000) ? 80U : 20U);

    uint8_t tlvBuf[96];
    size_t tlvLen = 0U;
    if (brcm_wdi_build_link_state_change_ex(localMac,
                                            Bssid,
                                            speedKbps,
                                            speedKbps,
                                            quality,
                                            effChan,
                                            bandId,
                                            (int32_t)((Rssi != 0) ? Rssi : -55),
                                            bwMhz,
                                            tlvBuf,
                                            sizeof(tlvBuf),
                                            &tlvLen) == BRCM_OK) {
        WlanSendWdiIndication(DevCtx,
                              WDI_INDICATION_LINK_STATE_CHANGE,
                              PortId,
                              0U,
                              NDIS_STATUS_SUCCESS,
                              tlvBuf,
                              (SIZE_T)tlvLen);
        if (LinkUp) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_LSC_SENT;
        }
    }
}

/*
 * Strictly serialized 1-IOCTL-at-a-time BCM4387 WCC connect sequence at PASSIVE_LEVEL:
 *   0. Radio UP if needed (mpc=0 -> WLC_UP -> event_msgs)
 *   1. Clean up prior peer & FlowRing
 *   2. Optional "wpaie" (verbatim RSNE or 0B clear)
 *   3. WLC_SET_INFRA (20) = 1
 *   4. WLC_SET_AUTH (22) = 0 (open-system 802.11 auth)
 *   5. WLC_SET_WSEC (134) = 0 / 0x02 (TKIP) / 0x04 (AES-CCMP)
 *   6. iovar "mfp" (+ optional "bip" 4B suite when MFP > 0)
 *   7. WLC_SET_WPA_AUTH (165) (with fallback to iovar "wpa_auth")
 *   8. iovar "sup_wpa" = 0 (Windows host supplicant runs 4-way handshake)
 *   9. Negotiated join chain:
 *      - v0 (default, BCM4387 M2): "join" v0 (70B, chanspec=0) -> "join" v0 (Conn->chanspec)
 *        -> WLC_SET_SSID (26) v0 (48B); ONLY try v1 if v0 returns BCME_VERSION/BADLEN/BUFTOOSHORT.
 *      - v1: "join" v1 (78B, chanspec=0) -> "join" v1 (Conn->chanspec)
 *        -> WLC_SET_SSID (26) v1 (52B) -> "join" v0 -> WLC_SET_SSID v0.
 */
static brcm_status_t WlanExecConnectSequencePassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _Inout_ brcm_connect_params_t *Conn)
{
    if (DevCtx == NULL || Conn == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return BRCM_ERR_INVALID_ARG;
    }

    if (!DevCtx->RadioBroughtUp) {
        brcm_status_t rst = WlanSyncSetRadioState(DevCtx, TRUE);
        if (rst != BRCM_OK) {
            return rst;
        }
    }

    WlanRemoveWifiPeerPassive(DevCtx);
    WlanTeardownTxFlowRingSyncPassive(DevCtx, APPLE_WLAN_FLOWRING_DELETE_WAIT_MS);

    uint32_t effMfp = Conn->mfp;
    if (Conn->mfp_from_rsne > effMfp) {
        effMfp = Conn->mfp_from_rsne;
    }

    WdfSpinLockAcquire(DevCtx->HwLock);
    DevCtx->ConnectStepMask     = 0UL;
    DevCtx->ConnectJoinVer      = 0UL;
    DevCtx->ConnectJoinErr      = 0L;
    DevCtx->AssocIndicated      = FALSE;
    DevCtx->NegotiatedMfp       = (UINT8)effMfp;
    DevCtx->HaveAssocInfo       = FALSE;
    RtlZeroMemory(&DevCtx->AssocInfo, sizeof(DevCtx->AssocInfo));
    DevCtx->AssocReqIesLen      = 0U;
    DevCtx->AssocRespIesLen     = 0U;
    brcm_eapol_rx_queue_clear(&DevCtx->EapolRxHold);
    DevCtx->LastConnectWsec     = (ULONG)Conn->wsec;
    DevCtx->LastConnectWpaAuth  = (ULONG)Conn->wpa_auth;
    DevCtx->LastConnectMfp      = (ULONG)effMfp;
    DevCtx->LastConnectWpaIeLen = (ULONG)Conn->wpaie_len;
    RtlZeroMemory(DevCtx->LastConnectStepName, sizeof(DevCtx->LastConnectStepName));
    RtlZeroMemory(DevCtx->LastConnectSsid, sizeof(DevCtx->LastConnectSsid));
    DevCtx->LastConnectSsidLen = (Conn->ssid_len <= BRCM_MSGBUF_MAX_SSID_LEN)
                                     ? Conn->ssid_len
                                     : (UINT8)BRCM_MSGBUF_MAX_SSID_LEN;
    if (DevCtx->LastConnectSsidLen > 0U) {
        RtlCopyMemory(DevCtx->LastConnectSsid, Conn->ssid, DevCtx->LastConnectSsidLen);
    }
    /* Preserve last secure (WPA/WPA2/WPA3) connect telemetry separately so Windows auto-fallback
     * to an Open network never overwrites secure-handshake diagnostics! */
    if (Conn->wsec != BRCM_WSEC_NONE || Conn->wpa_auth != BRCM_WPA_AUTH_DISABLED) {
        DevCtx->LastSecWsec           = (ULONG)Conn->wsec;
        DevCtx->LastSecWpaAuth        = (ULONG)Conn->wpa_auth;
        DevCtx->LastSecMfp            = (ULONG)effMfp;
        DevCtx->LastSecWpaIeLen       = (ULONG)Conn->wpaie_len;
        DevCtx->LastSecAssocReqIeLen  = 0UL;
        DevCtx->LastSecAssocRespIeLen = 0UL;
        DevCtx->EapolRxFirstKeyInfo   = 0UL;
        DevCtx->EapolTxFirstKeyInfo   = 0UL;
        DevCtx->EapolRxLastKeyInfo    = 0UL;
        DevCtx->EapolTxLastKeyInfo    = 0UL;
        DevCtx->EapolTxM4Count        = 0UL;
        DevCtx->AddKeyWaitMs          = 0UL;
        RtlZeroMemory(DevCtx->LastSecTargetBssid, sizeof(DevCtx->LastSecTargetBssid));
        if (Conn->has_bssid) {
            RtlCopyMemory(DevCtx->LastSecTargetBssid, Conn->bssid, 6U);
        }
        RtlZeroMemory(DevCtx->LastSecConnBssid, sizeof(DevCtx->LastSecConnBssid));
        DevCtx->LastSecBcnMeta = 0UL;
        RtlZeroMemory(DevCtx->LastSecBcnRsnHex, sizeof(DevCtx->LastSecBcnRsnHex));
        RtlZeroMemory(DevCtx->LastSecReqRsnHex, sizeof(DevCtx->LastSecReqRsnHex));
        RtlZeroMemory(DevCtx->LastSecConnectSsid, sizeof(DevCtx->LastSecConnectSsid));
        DevCtx->LastSecConnectSsidLen = DevCtx->LastConnectSsidLen;
        if (DevCtx->LastSecConnectSsidLen > 0U) {
            RtlCopyMemory(DevCtx->LastSecConnectSsid, Conn->ssid, DevCtx->LastSecConnectSsidLen);
        }
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    int16_t fwSt = 0;
    brcm_status_t st;

    /* 0. Clear or set RSN/WPA IE (best-effort) */
    {
        WlanSetConnectStepName(DevCtx, "wpaie");
        WLAN_WPAIE_ARG wpaIeArg;
        wpaIeArg.Ie    = (Conn->wpaie_len > 0U) ? Conn->wpaie : NULL;
        wpaIeArg.IeLen = Conn->wpaie_len;
        st = WlanExecIoctlSync(DevCtx, WlanSubmitSetWpaIe, &wpaIeArg,
                               APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
        if (st == BRCM_OK && fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_WPAIE;
        }
    }

    /* 1. WLC_SET_INFRA (20) = 1 */
    {
        WlanSetConnectStepName(DevCtx, "infra");
        uint32_t infraOn = 1U;
        st = WlanExecIoctlSync(DevCtx, WlanSubmitSetInfra, &infraOn,
                               APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
        if (st != BRCM_OK) {
            return st;
        }
        if (fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_INFRA;
        }
    }

    /* 2. WLC_SET_AUTH (22) = 0 (Open), 1 (Shared), or 3 (SAE for WPA3-Personal) */
    {
        WlanSetConnectStepName(DevCtx, "auth");
        uint32_t authVal = (Conn->auth_mode == BRCM_AUTH_SAE ||
                            Conn->auth_mode == BRCM_AUTH_SHARED)
                               ? Conn->auth_mode
                               : BRCM_AUTH_OPEN;
        st = WlanExecIoctlSync(DevCtx, WlanSubmitSetAuth, &authVal,
                               APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
        if (st != BRCM_OK) {
            return st;
        }
        if (fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_AUTH;
        }
    }

    /* 3. WLC_SET_WSEC (134) = 0 / 0x02 (TKIP) / 0x04 (AES-CCMP) */
    {
        WlanSetConnectStepName(DevCtx, "wsec");
        uint32_t wsecVal = Conn->wsec;
        st = WlanExecIoctlSync(DevCtx, WlanSubmitSetWsec, &wsecVal,
                               APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
        if (st != BRCM_OK) {
            return st;
        }
        if (fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_WSEC;
        }
    }

    /* 4. iovar "mfp" = 0 (Open) or 1 (CAPABLE) / 2 (REQUIRED) + optional "bip" 4B suite */
    {
        WlanSetConnectStepName(DevCtx, "mfp");
        uint32_t mfpVal = Conn->mfp;
        if (Conn->mfp_from_rsne > mfpVal) {
            mfpVal = Conn->mfp_from_rsne;
        }
        st = WlanSyncIovarSetU32(DevCtx, "mfp", mfpVal, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
        if (st != BRCM_OK) {
            return st;
        }
        if (fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_MFP;
        }
        if (mfpVal > BRCM_MFP_NONE && Conn->has_bip_suite) {
            WlanSetConnectStepName(DevCtx, "bip");
            int16_t bipFwSt = 0;
            (void)WlanSyncIovarSetBlob(DevCtx, "bip", Conn->bip_suite, sizeof(Conn->bip_suite),
                                       APPLE_WLAN_SYNC_IOCTL_MS, &bipFwSt);
        }
    }

    /* 5. iovar "wpa_auth" = 0 (Open) or 0x80 (WPA2_AUTH_PSK) matching Linux brcmfmac;
     *    fall back to direct WLC_SET_WPA_AUTH (165) only if the iovar fails. */
    {
        WlanSetConnectStepName(DevCtx, "wpa_auth");
        uint32_t wpaAuthVal = Conn->wpa_auth;
        st = WlanSyncIovarSetU32(DevCtx, "wpa_auth", wpaAuthVal,
                                 APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
        if (st == BRCM_OK && fwSt != 0) {
            st = WlanExecIoctlSync(DevCtx, WlanSubmitSetWpaAuth, &wpaAuthVal,
                                   APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
        }
        if (st != BRCM_OK) {
            return st;
        }
        if (fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_WPA_AUTH;
        }
    }

    /* 6. iovar "sup_wpa" = 0 (Windows host supplicant performs the 4-way handshake) */
    {
        WlanSetConnectStepName(DevCtx, "sup_wpa");
        st = WlanSyncIovarSetU32(DevCtx, "sup_wpa", 0U, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
        if (st != BRCM_OK) {
            return st;
        }
        if (fwSt == 0) {
            DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_SUP_WPA;
        }
    }

    /* 6b. Best-effort iovar "eap_restrict" = 0 so firmware never blocks EAPOL or post-key
     *     data frames in host-supplicant (sup_wpa=0) mode. */
    {
        WlanSetConnectStepName(DevCtx, "eap_restrict");
        int16_t eapFwSt = 0;
        (void)WlanSyncIovarSetU32(DevCtx, "eap_restrict", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &eapFwSt);
    }

    /* 6c. For WPA3-SAE, enable external SAE authentication in firmware so BRCM_EV_EXT_AUTH_REQ
     *     drives Windows WiFiCx SAE Commit/Confirm exchange cleanly. */
    if (Conn->wpa_auth == BRCM_WPA_AUTH_SAE || Conn->wdi_auth_algo == BRCM_WDI_AUTH_WPA3_SAE) {
        WlanSetConnectStepName(DevCtx, "sae_ext");
        int16_t saeFwSt = 0;
        (void)WlanSyncIovarSetU32(DevCtx, "sae_ext", 1U, APPLE_WLAN_STARTUP_IOCTL_MS, &saeFwSt);
        WdfSpinLockAcquire(DevCtx->HwLock);
        DevCtx->SaeInProgress = TRUE;
        DevCtx->SaeChanspec   = Conn->chanspec;
        if (Conn->has_bssid) {
            RtlCopyMemory(DevCtx->SaePeerBssid, Conn->bssid, 6U);
        }
        WdfSpinLockRelease(DevCtx->HwLock);
    }

    /* 7. Negotiated join sequence: */
    {
        WlanSetConnectStepName(DevCtx, "join");
        uint8_t negotiatedVer = DevCtx->NegotiatedJoinVer;
        brcm_join_op_kind_t plan[6];
        RtlZeroMemory(plan, sizeof(plan));
        size_t planCount = brcm_msgbuf_build_join_plan(negotiatedVer,
                                                       (Conn->chanspec != 0U) ? true : false,
                                                       plan,
                                                       ARRAYSIZE(plan));
        BOOLEAN v0VerMismatch = FALSE;
        st   = BRCM_ERR_HW_FAULT;
        fwSt = -1;

        for (size_t i = 0U; i < planCount; i++) {
            WLAN_JOIN_OP_ARG joinArg;
            joinArg.Params = Conn;
            joinArg.OpKind = plan[i];
            DevCtx->ConnectJoinVer = (ULONG)plan[i];
            st = WlanExecIoctlSync(DevCtx, WlanSubmitJoinOp, &joinArg,
                                   APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            if (st != BRCM_OK || fwSt == 0) {
                break;
            }
            if (negotiatedVer == 0U && brcm_msgbuf_join_err_is_ver_mismatch(fwSt)) {
                v0VerMismatch = TRUE;
            }
        }

        if (negotiatedVer == 0U && st == BRCM_OK && fwSt != 0 && v0VerMismatch) {
            static const brcm_join_op_kind_t kV1Fallback[3] = {
                BRCM_JOIN_OP_EXT_V2_ALLCH,
                BRCM_JOIN_OP_EXT_V1_ALLCH,
                BRCM_JOIN_OP_SSID_V1
            };
            for (size_t i = 0U; i < ARRAYSIZE(kV1Fallback); i++) {
                WLAN_JOIN_OP_ARG joinArg;
                joinArg.Params = Conn;
                joinArg.OpKind = kV1Fallback[i];
                DevCtx->ConnectJoinVer = (ULONG)kV1Fallback[i];
                st = WlanExecIoctlSync(DevCtx, WlanSubmitJoinOp, &joinArg,
                                       APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
                if (st != BRCM_OK || fwSt == 0) {
                    break;
                }
            }
        }
    }

    DevCtx->ConnectJoinErr = (st == BRCM_OK) ? (LONG)fwSt : (LONG)st;
    if (st == BRCM_OK && fwSt == 0) {
        DevCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_JOIN_OK;
        return BRCM_OK;
    }
    return (st != BRCM_OK) ? st : BRCM_ERR_HW_FAULT;
}

static VOID WlanDiagQueryMacIfNeeded(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    BOOLEAN hasMac = FALSE;
    WdfSpinLockAcquire(DevCtx->HwLock);
    hasMac = WlanDiagHasNonZeroMac(DevCtx->MacAddress);
    WdfSpinLockRelease(DevCtx->HwLock);

    if (hasMac || !DevCtx->MsgBuf.initialized || DevCtx->DeviceQuiesced) {
        return;
    }

    int16_t fwSt = 0;
    uint16_t respLen = 0U;
    UCHAR respBuf[32];
    RtlZeroMemory(respBuf, sizeof(respBuf));

    brcm_status_t st = WlanExecIoctlSync(DevCtx,
                                         WlanSubmitGetMac,
                                         NULL,
                                         APPLE_WLAN_DIAG_MAC_TIMEOUT_MS,
                                         &fwSt,
                                         respBuf,
                                         sizeof(respBuf),
                                         &respLen);
    if (st == BRCM_OK && fwSt == 0 && respLen >= 6U && WlanDiagIsValidUnicastMac(respBuf)) {
        WdfSpinLockAcquire(DevCtx->HwLock);
        RtlCopyMemory(DevCtx->MacAddress, respBuf, 6U);
        WdfSpinLockRelease(DevCtx->HwLock);
    }
}

/* ==========================================================================
 * Dedicated PASSIVE_LEVEL WDI Work Item (Connect / Keys / Scan / Assoc / Reset)
 * ========================================================================== */

static VOID WlanCompleteHeldWdiRequest(
    _In_ WIFIREQUEST Request,
    _In_ NDIS_STATUS WdiStatus)
{
    UINT inLen = 0U;
    UINT outLen = 0U;
    PVOID buf = WifiRequestGetInOutBuffer(Request, &inLen, &outLen);
    if (buf != NULL && outLen >= sizeof(WDI_MESSAGE_HEADER)) {
        PWDI_MESSAGE_HEADER hdr = (PWDI_MESSAGE_HEADER)buf;
        hdr->Status = WdiStatus;
        WifiRequestComplete(Request, STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    } else {
        WifiRequestComplete(Request, STATUS_SUCCESS, 0U);
    }
}

static VOID WlanRecoverFromFwTrapPassive(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->DeviceQuiesced || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    ULONG trapCount = 0U, trapAddr = 0U, trapFlags = 0U, trapD2h = 0U, lastCmd = 0U;
    char stepName[24];
    char lastIovar[24];
    RtlZeroMemory(stepName, sizeof(stepName));
    RtlZeroMemory(lastIovar, sizeof(lastIovar));

    WdfSpinLockAcquire(DevCtx->HwLock);
    trapCount = DevCtx->FwTrapCount;
    trapAddr  = DevCtx->LastTrapAddr;
    trapFlags = DevCtx->LastTrapFlags;
    trapD2h   = DevCtx->LastTrapD2hMb;
    lastCmd   = DevCtx->MsgBuf.last_ioctl_cmd;
    RtlCopyMemory(stepName, DevCtx->LastConnectStepName, sizeof(stepName));
    RtlCopyMemory(lastIovar, DevCtx->MsgBuf.last_ioctl_iovar, sizeof(lastIovar));
    stepName[sizeof(stepName) - 1U]   = '\0';
    lastIovar[sizeof(lastIovar) - 1U] = '\0';
    WdfSpinLockRelease(DevCtx->HwLock);

    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
               "AppleWlanBt: FW TRAP #%lu detected (addr=0x%08lX flags=0x%08lX d2h=0x%08lX step=%s cmd=%lu iovar=%s) - dumping 2KB console & recovering\n",
               trapCount, trapAddr, trapFlags, trapD2h,
               (stepName[0] != '\0') ? stepName : "-",
               lastCmd,
               (lastIovar[0] != '\0') ? lastIovar : "-");

    /* Capture full 2048-byte trap header + stack backtrace to registry BEFORE touching TCM! */
    WlanPublishTrapConsoleSnapshot(DevCtx);
    WlanPublishDiagRegistryEx(DevCtx, TRUE);

    /* Stop task watchdog timer before quiescing/rebuilding MsgBuf rings */
    if (DevCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
        (void)WdfTimerStop(DevCtx->TaskWatchdogTimer, TRUE);
    }

    /* Serialize hardware teardown under IoctlMutex (WorkDrainMutex is already held) */
    (void)KeWaitForSingleObject(&DevCtx->IoctlMutex, Executive, KernelMode, FALSE, NULL);

    BOOLEAN wasConnected = FALSE;
    UCHAR oldBssid[6];
    UINT16 discPort = 0U;
    WIFIREQUEST droppedReqs[APPLE_WLAN_WORK_QUEUE_DEPTH];
    UINT32 droppedCount = 0U;
    RtlZeroMemory(oldBssid, sizeof(oldBssid));
    RtlZeroMemory(droppedReqs, sizeof(droppedReqs));

    WdfSpinLockAcquire(DevCtx->HwLock);
    wasConnected = DevCtx->Connected;
    RtlCopyMemory(oldBssid, DevCtx->ConnectedBssid, sizeof(oldBssid));
    discPort = (DevCtx->StationPortId != 0U)
                   ? DevCtx->StationPortId
                   : DevCtx->ActiveConnectPortId;

    DevCtx->Connected        = FALSE;
    DevCtx->LinkUp           = FALSE;
    DevCtx->AssocFailed      = TRUE;
    DevCtx->AssocIndicated   = FALSE;
    brcm_eapol_rx_queue_clear(&DevCtx->EapolRxHold);
    DevCtx->AssocStatus      = BRCM_E_STATUS_FAIL;
    DevCtx->ActiveTxFlowId   = 0U;
    DevCtx->DeletingTxFlowId = 0U;
    DevCtx->SyncIoctlTransId = 0U;

    /* Detach TX queue owners so NetAdapterCx TX queues never wedge; TxSlotBusy[]
     * is cleared only AFTER MsgBuf quiesce / chip reset below. */
    for (UINT32 s = 0U; s < APPLE_WLAN_TX_POOL_COUNT; s++) {
        if (DevCtx->TxSlotBusy[s]) {
            PAPPLE_WLAN_QUEUE_CONTEXT owner = DevCtx->TxSlotOwner[s];
            DevCtx->TxSlotOwner[s] = NULL;
            if (owner != NULL) {
                owner->ReadyToComplete++;
            }
        }
    }

    WlanAbortPendingWdiTasksLocked(DevCtx, NDIS_STATUS_ADAPTER_NOT_READY);

    /* Flush stale queued WDI work items (deferred cipher-key requests etc.) */
    while (DevCtx->WorkQueueCount > 0U) {
        PAPPLE_WLAN_WORK_ENTRY q = &DevCtx->WorkQueue[DevCtx->WorkQueueHead];
        if (q->HeldRequest != WDF_NO_HANDLE && droppedCount < APPLE_WLAN_WORK_QUEUE_DEPTH) {
            droppedReqs[droppedCount++] = q->HeldRequest;
        }
        RtlZeroMemory(q, sizeof(*q));
        DevCtx->WorkQueueHead = (DevCtx->WorkQueueHead + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
        DevCtx->WorkQueueCount--;
    }
    DevCtx->WorkQueueHead = 0U;
    DevCtx->WorkQueueTail = 0U;
    WdfSpinLockRelease(DevCtx->HwLock);

    for (UINT32 i = 0U; i < droppedCount; i++) {
        WlanCompleteHeldWdiRequest(droppedReqs[i], NDIS_STATUS_ADAPTER_NOT_READY);
    }

    WlanFlushPendingWdiIndications(DevCtx);
    WlanRemoveWifiPeerPassive(DevCtx);
    WlanSetAdapterMediaStatePassive(DevCtx, FALSE, 0ULL);

    if (wasConnected && WlanDiagHasNonZeroMac(oldBssid)) {
        uint8_t tlvBuf[64];
        size_t tlvLen = 0U;
        if (brcm_wdi_build_disassociation(oldBssid, 1U, true,
                                          tlvBuf, sizeof(tlvBuf), &tlvLen) == BRCM_OK) {
            WlanSendWdiIndication(DevCtx,
                                  WDI_INDICATION_DISASSOCIATION,
                                  discPort,
                                  0U,
                                  NDIS_STATUS_SUCCESS,
                                  tlvBuf,
                                  (SIZE_T)tlvLen);
        }
    }

    WlanNotifyAllTxQueues(DevCtx);

    /* Synchronize with HwLock + DIRQL ISR before quiescing dead MsgBuf rings */
    WlanSetFwReadySerialized(DevCtx, FALSE, FALSE);
    DevCtx->RadioBroughtUp = FALSE;
    (void)brcm_msgbuf_quiesce(&DevCtx->MsgBuf);

    (void)KeReleaseMutex(&DevCtx->IoctlMutex, FALSE);

    /* Rate-limit reloads so repeated hardware faults never spin in an infinite loop */
    uint64_t nowMs = (uint64_t)(KeQueryInterruptTime() / 10000ULL);
    if (!brcm_fw_trap_recovery_allow(&DevCtx->TrapRecovery, nowMs)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: FW trap recovery rate-limited (traps=%u recoveries=%u throttled=%u); staying offline.\n",
                   DevCtx->TrapRecovery.total_traps,
                   DevCtx->TrapRecovery.total_recoveries,
                   DevCtx->TrapRecovery.throttled_count);
        WdfSpinLockAcquire(DevCtx->HwLock);
        DevCtx->FwRecoveryPending = FALSE;
        WdfSpinLockRelease(DevCtx->HwLock);
        WlanPublishDiagRegistryEx(DevCtx, TRUE);
        return;
    }

    if (DevCtx->DeviceQuiesced) {
        WdfSpinLockAcquire(DevCtx->HwLock);
        DevCtx->FwRecoveryPending = FALSE;
        WdfSpinLockRelease(DevCtx->HwLock);
        return;
    }

    /* Re-sync PCIe BAR0/BAR2 windows and cold-reload firmware + MsgBuf + RX rings */
    WlanEnsurePciCommandEnabled(DevCtx);
    WlanInvalidateBar0WindowsSerialized(DevCtx);
    (void)brcm_pcie_sync_bar2_config(&DevCtx->BrcmDev);

    WdfSpinLockAcquire(DevCtx->HwLock);
    DevCtx->FwTrapDetected = FALSE;
    WdfSpinLockRelease(DevCtx->HwLock);

    NTSTATUS bootSt = WlanBringUpFirmwareAndRx(DevCtx);
    if (NT_SUCCESS(bootSt) && DevCtx->FwReady && DevCtx->MsgBuf.initialized &&
        !DevCtx->FwTrapDetected && !DevCtx->DeviceQuiesced) {
        WlanDiagQueryMacIfNeeded(DevCtx);
        WlanAckAndRearmMsiSerialized(DevCtx);
        WdfSpinLockAcquire(DevCtx->HwLock);
        DevCtx->FwRecoveryCount++;
        DevCtx->FwRecoveryPending = FALSE;
        WdfSpinLockRelease(DevCtx->HwLock);

        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
                   "AppleWlanBt: FW trap auto-recovery #%lu succeeded (fwid=0x%08X quirks=0x%lX); Wi-Fi ready.\n",
                   DevCtx->FwRecoveryCount, DevCtx->SharedInfo.fwid, DevCtx->FwQuirkPatches);
    } else {
        WdfSpinLockAcquire(DevCtx->HwLock);
        DevCtx->FwRecoveryPending = FALSE;
        WdfSpinLockRelease(DevCtx->HwLock);

        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                   "AppleWlanBt: FW trap auto-recovery reload failed (nt=0x%08X).\n",
                   bootSt);
    }

    WlanPublishDiagRegistryEx(DevCtx, TRUE);
}

_Use_decl_annotations_
VOID AppleWlanEvtWdiWorkItem(WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    if (device == WDF_NO_HANDLE) {
        return;
    }
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(device);
    if (devCtx == NULL) {
        return;
    }

    (void)KeWaitForSingleObject(&devCtx->WorkDrainMutex, Executive, KernelMode, FALSE, NULL);

    for (;;) {
        BOOLEAN runRecovery = FALSE;
        BOOLEAN haveEntry = FALSE;
        BOOLEAN quiesced = FALSE;

        WdfSpinLockAcquire(devCtx->HwLock);
        if (devCtx->FwRecoveryPending && !devCtx->DeviceQuiesced) {
            runRecovery = TRUE;
        } else {
            quiesced = (devCtx->DeviceQuiesced || !devCtx->FwReady || !devCtx->MsgBuf.initialized)
                           ? TRUE
                           : FALSE;
            if (devCtx->WorkQueueCount > 0U) {
                devCtx->ActiveWorkEntry = devCtx->WorkQueue[devCtx->WorkQueueHead];
                RtlZeroMemory(&devCtx->WorkQueue[devCtx->WorkQueueHead], sizeof(APPLE_WLAN_WORK_ENTRY));
                devCtx->WorkQueueHead = (devCtx->WorkQueueHead + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount--;
                haveEntry = TRUE;
            }
        }
        WdfSpinLockRelease(devCtx->HwLock);

        if (runRecovery) {
            WlanRecoverFromFwTrapPassive(devCtx);
            continue;
        }

        if (!haveEntry) {
            break;
        }

        PAPPLE_WLAN_WORK_ENTRY entry = &devCtx->ActiveWorkEntry;
        if (entry->Kind == APPLE_WLAN_WORK_FW_TRAP_RECOVERY) {
            if (devCtx->FwTrapDetected && !devCtx->DeviceQuiesced) {
                WlanRecoverFromFwTrapPassive(devCtx);
            }
            continue;
        }
        if (quiesced) {
            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, NDIS_STATUS_ADAPTER_NOT_READY);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            continue;
        }

        switch (entry->Kind) {
        case APPLE_WLAN_WORK_OPEN:
            WlanDiagQueryMacIfNeeded(devCtx);
            break;

        case APPLE_WLAN_WORK_SCAN: {
            if (!devCtx->RadioBroughtUp) {
                (void)WlanSyncSetRadioState(devCtx, TRUE);
            }

            uint16_t syncId = 0U;
            WlanEnsureBssCachePrevPassive(devCtx);
            WdfSpinLockAcquire(devCtx->HwLock);
            devCtx->LastScanParams      = entry->u.Scan;
            devCtx->ScanV1FallbackTried = FALSE;
            devCtx->NextScanSyncId++;
            if (devCtx->NextScanSyncId == 0U) {
                devCtx->NextScanSyncId = 1U;
            }
            syncId = devCtx->NextScanSyncId;
            WlanMergeBssCacheIntoPrevLocked(devCtx);
            brcm_bss_cache_reset(&devCtx->BssCache, syncId);
            devCtx->LastIndicatedBssCount = 0U;
            WdfSpinLockRelease(devCtx->HwLock);

            int16_t fwSt = 0;
            brcm_status_t st = WlanExecEscanWithNegotiation(devCtx, &entry->u.Scan, syncId, &fwSt);

            if (st != BRCM_OK || fwSt != 0) {
                /* Firmware rejected escan — fail scan M4 cleanly without waiting for watchdog */
                UINT32 failTxId = 0U;
                UINT16 failPort = entry->PortId;
                UINT16 failMsg  = (entry->MsgId != 0U) ? entry->MsgId : WDI_TASK_SCAN;
                WdfSpinLockAcquire(devCtx->HwLock);
                if (devCtx->ScanTaskPending && devCtx->ActiveScanTxId == entry->TransactionId) {
                    failTxId                      = devCtx->ActiveScanTxId;
                    failPort                      = devCtx->ActiveScanPortId;
                    devCtx->ScanTaskPending       = FALSE;
                    devCtx->ActiveScanTxId        = 0U;
                    devCtx->ScanTaskDeadlineTicks = 0ULL;
                }
                WdfSpinLockRelease(devCtx->HwLock);
                if (failTxId != 0U) {
                    WlanSendWdiIndication(devCtx, failMsg, failPort, failTxId,
                                          NDIS_STATUS_FAILURE, NULL, 0U);
                }
                WlanPublishDiagRegistry(devCtx);
            }
            break;
        }

        case APPLE_WLAN_WORK_CONNECT: {
            brcm_status_t jst = WlanExecConnectSequencePassive(devCtx, &entry->u.Connect);
            WlanPublishDiagRegistryEx(devCtx, TRUE);
            if (jst != BRCM_OK) {
                /* Join sequence rejected by firmware; report failure immediately */
                UINT32 failTxId = 0U;
                UINT16 failPort = entry->PortId;
                UCHAR failBssid[6];
                UCHAR failSsid[BRCM_MSGBUF_MAX_SSID_LEN];
                UINT8 failSsidLen = 0U;
                UINT32 failAuth = BRCM_WDI_AUTH_OPEN;
                UINT32 failCipher = BRCM_WDI_CIPHER_NONE;
                UINT8 failChan = 0U;

                RtlZeroMemory(failBssid, sizeof(failBssid));
                RtlZeroMemory(failSsid, sizeof(failSsid));

                WdfSpinLockAcquire(devCtx->HwLock);
                devCtx->Connected   = FALSE;
                devCtx->AssocFailed = TRUE;
                devCtx->AssocStatus = BRCM_E_STATUS_FAIL;
                if (devCtx->ConnectTaskPending &&
                    devCtx->ActiveConnectTxId == entry->TransactionId) {
                    failTxId                         = devCtx->ActiveConnectTxId;
                    failPort                         = devCtx->ActiveConnectPortId;
                    devCtx->ConnectTaskPending       = FALSE;
                    devCtx->ActiveConnectTxId        = 0U;
                    devCtx->ConnectTaskDeadlineTicks = 0ULL;
                }
                RtlCopyMemory(failBssid, devCtx->ConnectedBssid, 6U);
                failSsidLen = devCtx->TargetSsidLen;
                if (failSsidLen > BRCM_MSGBUF_MAX_SSID_LEN) {
                    failSsidLen = BRCM_MSGBUF_MAX_SSID_LEN;
                }
                if (failSsidLen > 0U) {
                    RtlCopyMemory(failSsid, devCtx->TargetSsid, failSsidLen);
                }
                failAuth   = devCtx->TargetAuthAlgo;
                failCipher = devCtx->TargetCipherAlgo;
                failChan   = devCtx->ConnectedChannel;
                WdfSpinLockRelease(devCtx->HwLock);

                if (failTxId != 0U) {
                    WlanEmitAssocResultPassive(devCtx, failPort, failBssid,
                                               failSsid, failSsidLen,
                                               failAuth, failCipher,
                                               BRCM_E_STATUS_FAIL, failChan);
                    WlanSendWdiIndication(devCtx, WDI_TASK_CONNECT, failPort, failTxId,
                                          NDIS_STATUS_FAILURE, NULL, 0U);
                }
            }
            break;
        }

        case APPLE_WLAN_WORK_ASSOC_COMPLETE: {
            UINT32 connTxId = 0U;
            UINT16 connPort = entry->PortId;
            UCHAR bssid[6];
            UCHAR ssid[BRCM_MSGBUF_MAX_SSID_LEN];
            UINT8 ssidLen = 0U;
            UINT32 authAlgo = BRCM_WDI_AUTH_OPEN;
            UINT32 cipherAlgo = BRCM_WDI_CIPHER_NONE;
            UINT32 assocStatus = entry->AssocSuccess ? BRCM_E_STATUS_SUCCESS : BRCM_E_STATUS_FAIL;
            UINT8 channel = 0U;
            INT16 rssi = -55;
            BOOLEAN isConnNow = FALSE;
            BOOLEAN startDataPoll = FALSE;
            BOOLEAN staleEvent = FALSE;

            RtlZeroMemory(bssid, sizeof(bssid));
            RtlZeroMemory(ssid, sizeof(ssid));

            WdfSpinLockAcquire(devCtx->HwLock);
            if (entry->TransactionId != 0U) {
                if (devCtx->ConnectTaskPending &&
                    devCtx->ActiveConnectTxId == entry->TransactionId) {
                    connTxId                         = devCtx->ActiveConnectTxId;
                    connPort                         = devCtx->ActiveConnectPortId;
                    devCtx->ConnectTaskPending       = FALSE;
                    devCtx->ActiveConnectTxId        = 0U;
                    devCtx->ConnectIoctlTransId      = 0U;
                    devCtx->ConnectTaskDeadlineTicks = 0ULL;
                } else {
                    /* Superseded or already timed-out connect event: do not disturb active task */
                    staleEvent = TRUE;
                }
            } else if (devCtx->ConnectTaskPending) {
                /* Stale non-WDI (e.g. DIAG_CONNECT) event must not abort a newer WDI_TASK_CONNECT */
                staleEvent = TRUE;
            } else if (connPort == 0U) {
                connPort = devCtx->StationPortId;
            }
            if (!staleEvent) {
                if (WlanDiagHasNonZeroMac(entry->PeerBssid)) {
                    RtlCopyMemory(bssid, entry->PeerBssid, 6U);
                } else {
                    RtlCopyMemory(bssid, devCtx->ConnectedBssid, 6U);
                }
                ssidLen = devCtx->TargetSsidLen;
                if (ssidLen > BRCM_MSGBUF_MAX_SSID_LEN) {
                    ssidLen = BRCM_MSGBUF_MAX_SSID_LEN;
                }
                if (ssidLen > 0U) {
                    RtlCopyMemory(ssid, devCtx->TargetSsid, ssidLen);
                }
                authAlgo    = devCtx->TargetAuthAlgo;
                cipherAlgo  = devCtx->TargetCipherAlgo;
                assocStatus = devCtx->AssocStatus;
                channel     = devCtx->ConnectedChannel;
                rssi        = (devCtx->ConnectedRssi != 0) ? devCtx->ConnectedRssi : -55;
                isConnNow   = (entry->AssocSuccess && devCtx->Connected) ? TRUE : FALSE;
                if (isConnNow && !devCtx->DeviceQuiesced) {
                    startDataPoll = TRUE;
                }
            }
            WdfSpinLockRelease(devCtx->HwLock);

            if (staleEvent) {
                break;
            }

            if (isConnNow) {
                /* Exact WiFiCx association activation order at PASSIVE_LEVEL:
                 * 0. Enforce mpc=0 + WLC_SET_PM=PowerSaveMode (default PM_OFF) post-connect
                 *    so firmware never engages PM_FAST 100-300 ms DTIM sleep spikes.
                 * 0b. Query real assoc_info + assoc_req_ies + assoc_resp_ies from BCM4387
                 *     so WDI_TLV_ASSOC_REQUEST_FRAME carries the exact over-the-air RSN IE
                 * 1. Create TX FlowRing (0x03) and wait <= 500ms for FLOW_RING_CREATE_C (0x04)
                 * 2. Register AP peer via WifiAdapterAddPeer
                 * 3. Emit WDI_INDICATION_ASSOCIATION_RESULT
                 * 4. Set NetAdapter media state Connected
                 * 5. Emit WDI_INDICATION_LINK_STATE_CHANGE (with WDI_TLV_LINK_INFO 0x0204)
                 * 6. Emit WDI_TASK_CONNECT M4 completion
                 * 7. Open AssocIndicated gate & wake RxQueue to replay any early EAPOL M1! */
                {
                    int16_t pmFwSt = 0;
                    (void)WlanSyncIovarSetU32(devCtx, "mpc", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &pmFwSt);
                    WlanApplyPowerSaveModeSync(devCtx, devCtx->PowerSaveMode);
                }
                WlanQueryAssocIesPassive(devCtx);
                (void)WlanEnsureTxFlowRingSyncPassive(devCtx);
                WlanAddWifiPeerPassive(devCtx, bssid);
                WlanEmitAssocResultPassive(devCtx, connPort, bssid, ssid, ssidLen,
                                           authAlgo, cipherAlgo, BRCM_E_STATUS_SUCCESS, channel);
                WlanSetAdapterMediaStatePassive(devCtx, TRUE, APPLE_WLAN_WIFI6E_MAX_BPS);
                WlanEmitLinkStateChangePassive(devCtx, connPort, TRUE, bssid, channel, rssi);
                if (connTxId != 0U) {
                    UINT16 m4Msg = (entry->MsgId != 0U) ? entry->MsgId : WDI_TASK_CONNECT;
                    WlanSendWdiIndication(devCtx, m4Msg, connPort, connTxId,
                                          NDIS_STATUS_SUCCESS, NULL, 0U);
                    devCtx->ConnectStepMask |= APPLE_WLAN_CSTEP_M4_SENT;
                }
                NETPACKETQUEUE rxQ = WDF_NO_HANDLE;
                WdfSpinLockAcquire(devCtx->HwLock);
                if (devCtx->Connected) {
                    devCtx->AssocIndicated = TRUE;
                }
                rxQ = devCtx->RxQueue;
                if (devCtx->RxQueueCancelled) {
                    rxQ = WDF_NO_HANDLE;
                }
                WdfSpinLockRelease(devCtx->HwLock);

                WlanNotifyAllTxQueues(devCtx);
                if (rxQ != WDF_NO_HANDLE) {
                    NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
                }
                if (startDataPoll && devCtx->TaskWatchdogTimer != WDF_NO_HANDLE &&
                    !devCtx->DeviceQuiesced) {
                    ULONG pollMs = (InterlockedCompareExchange(&devCtx->MsiCount, 0, 0) > 0)
                                       ? APPLE_WLAN_DATAPATH_STALL_POLL_MS
                                       : APPLE_WLAN_DATAPATH_POLL_MS;
                    (void)WdfTimerStart(devCtx->TaskWatchdogTimer,
                                        WDF_REL_TIMEOUT_IN_MS(pollMs));
                }
            } else {
                WlanEmitAssocResultPassive(devCtx, connPort, bssid, ssid, ssidLen,
                                           authAlgo, cipherAlgo,
                                           (assocStatus != 0U) ? assocStatus : BRCM_E_STATUS_FAIL,
                                           channel);
                if (connTxId != 0U) {
                    UINT16 m4Msg = (entry->MsgId != 0U) ? entry->MsgId : WDI_TASK_CONNECT;
                    WlanSendWdiIndication(devCtx, m4Msg, connPort, connTxId,
                                          NDIS_STATUS_FAILURE, NULL, 0U);
                }
            }
            WlanPublishDiagRegistryEx(devCtx, TRUE);
            break;
        }

        case APPLE_WLAN_WORK_ADD_CIPHER_KEYS: {
            NDIS_STATUS keyWdiStatus = NDIS_STATUS_SUCCESS;
            UCHAR connBssid[6];
            BOOLEAN hasPairwiseAdd = FALSE;
            for (size_t k = 0U; k < entry->KeyCount && k < APPLE_WLAN_MAX_WDI_KEYS; k++) {
                if (!entry->u.Keys[k].is_delete && entry->u.Keys[k].is_pairwise) {
                    hasPairwiseAdd = TRUE;
                    break;
                }
            }

            if (hasPairwiseAdd) {
                /*
                 * Broadcom brcmf_netdev_wait_pend8021x equivalent:
                 * Windows nwifi.sys submits unencrypted EAPOL M4 to NetTxQueue and
                 * immediately issues WDI_SET_ADD_CIPHER_KEYS (PTK) in the exact same
                 * millisecond. Without waiting for M4 to be submitted, completed via
                 * D2H_TX_STATUS, and transmitted on the air, H2D control iovar "wsec_key"
                 * overtakes M4 in firmware, causing BCM4388 to encrypt/drop M4 and the AP
                 * to flood M3 retries followed by DEAUTH Reason 2 (PREV_AUTH_NOT_VALID).
                 */
                WlanNotifyAllTxQueues(devCtx);
                ULONG waitedMs = 0U;
                for (ULONG step = 0U; step < 60U; step++) { /* up to 120 ms */
                    UINT32 inFlight = 0U;
                    ULONG  m4Seen   = 0U;
                    WdfSpinLockAcquire(devCtx->HwLock);
                    WlanReapTxCompletionsLocked(devCtx);
                    m4Seen = devCtx->EapolTxM4Count;
                    for (UINT32 s = 0U; s < APPLE_WLAN_TX_POOL_COUNT; s++) {
                        if (devCtx->TxSlotBusy[s]) {
                            inFlight++;
                        }
                    }
                    WdfSpinLockRelease(devCtx->HwLock);

                    if (m4Seen > 0U && inFlight == 0U) {
                        break;
                    }
                    if (waitedMs >= 50U && inFlight == 0U) {
                        break;
                    }
                    WlanDiagSleepMs(2U);
                    waitedMs += 2U;
                }
                /* Allow BCM4388 MAC FIFO + over-the-air 802.11 ACK for M4 to finish */
                WlanDiagSleepMs(35U);
                waitedMs += 35U;
                WdfSpinLockAcquire(devCtx->HwLock);
                devCtx->AddKeyWaitMs = waitedMs;
                WdfSpinLockRelease(devCtx->HwLock);
            }

            WdfSpinLockAcquire(devCtx->HwLock);
            RtlCopyMemory(connBssid, devCtx->ConnectedBssid, 6U);
            WdfSpinLockRelease(devCtx->HwLock);

            for (size_t k = 0U; k < entry->KeyCount && k < APPLE_WLAN_MAX_WDI_KEYS; k++) {
                brcm_wsec_key_t *key = &entry->u.Keys[k];
                if (key->is_pairwise && !WlanDiagHasNonZeroMac(key->peer_mac) &&
                    WlanDiagHasNonZeroMac(connBssid)) {
                    RtlCopyMemory(key->peer_mac, connBssid, 6U);
                }
                int16_t fwSt = 0;
                brcm_status_t st = WlanExecIoctlSync(devCtx, WlanSubmitSetWsecKey, key,
                                                     APPLE_WLAN_SYNC_IOCTL_MS, &fwSt,
                                                     NULL, 0U, NULL);
                if (st == BRCM_OK && fwSt == 0) {
                    WdfSpinLockAcquire(devCtx->HwLock);
                    devCtx->KeysInstalledCount++;
                    devCtx->WsecKeyCountOk++;
                    WdfSpinLockRelease(devCtx->HwLock);
                } else {
                    WdfSpinLockAcquire(devCtx->HwLock);
                    devCtx->WsecKeyCountFail++;
                    devCtx->WsecKeyLastErr = (st == BRCM_OK) ? (LONG)fwSt : (LONG)st;
                    WdfSpinLockRelease(devCtx->HwLock);
                    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                               "AppleWlanBt: wsec_key[%Iu] idx=%u pw=%u algo=%u len=%u failed (st=%d fw=%d)\n",
                               k, key->key_index, key->is_pairwise ? 1U : 0U,
                               key->algo, key->key_len, (int)st, (int)fwSt);
                    /* Fail request on transport error or PTK/GTK failure; tolerate optional IGTK reject */
                    if (st != BRCM_OK || key->key_index < 4U) {
                        keyWdiStatus = NDIS_STATUS_FAILURE;
                        break;
                    }
                }
            }

            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, keyWdiStatus);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            WlanPublishDiagRegistry(devCtx);
            break;
        }

        case APPLE_WLAN_WORK_DELETE_CIPHER_KEYS: {
            for (size_t k = 0U; k < entry->KeyCount && k < APPLE_WLAN_MAX_WDI_KEYS; k++) {
                int16_t fwSt = 0;
                (void)WlanExecIoctlSync(devCtx, WlanSubmitDeleteWsecKey, &entry->u.Keys[k],
                                        APPLE_WLAN_SYNC_IOCTL_MS, &fwSt,
                                        NULL, 0U, NULL);
            }
            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, NDIS_STATUS_SUCCESS);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            break;
        }

        case APPLE_WLAN_WORK_DISCONNECT:
        case APPLE_WLAN_WORK_DOT11_RESET: {
            WlanTeardownTxFlowRingSyncPassive(devCtx, APPLE_WLAN_FLOWRING_DELETE_WAIT_MS);

            WlanRemoveWifiPeerPassive(devCtx);
            WlanSetAdapterMediaStatePassive(devCtx, FALSE, 0ULL);

            WLAN_DISASSOC_ARG disArg;
            disArg.Bssid  = entry->PeerBssid;
            disArg.Reason = 3U; /* IEEE 802.11 DEAUTH_LEAVING */
            int16_t fwSt = 0;
            (void)WlanExecIoctlSync(devCtx, WlanSubmitDisassocEx, &disArg,
                                    1000U, &fwSt, NULL, 0U, NULL);

            if (entry->Kind == APPLE_WLAN_WORK_DISCONNECT) {
                UINT32 discTxId = 0U;
                UINT16 discPort = entry->PortId;
                WdfSpinLockAcquire(devCtx->HwLock);
                if (devCtx->DisconnectTaskPending &&
                    devCtx->ActiveDisconnectTxId == entry->TransactionId) {
                    discTxId                      = devCtx->ActiveDisconnectTxId;
                    discPort                      = devCtx->ActiveDisconnectPortId;
                    devCtx->DisconnectTaskPending = FALSE;
                    devCtx->ActiveDisconnectTxId  = 0U;
                }
                WdfSpinLockRelease(devCtx->HwLock);
                if (discTxId != 0U) {
                    WlanSendWdiIndication(devCtx, WDI_TASK_DISCONNECT, discPort, discTxId,
                                          NDIS_STATUS_SUCCESS, NULL, 0U);
                }
            } else {
                WlanSendWdiIndication(devCtx, WDI_TASK_DOT11_RESET, entry->PortId,
                                      entry->TransactionId, NDIS_STATUS_SUCCESS, NULL, 0U);
            }
            WlanPublishDiagRegistryEx(devCtx, TRUE);
            break;
        }

        case APPLE_WLAN_WORK_DISASSOC_CLEANUP: {
            UINT32 reason = 0U;
            WlanTeardownTxFlowRingSyncPassive(devCtx, APPLE_WLAN_FLOWRING_DELETE_WAIT_MS);
            WdfSpinLockAcquire(devCtx->HwLock);
            reason = devCtx->LastDisassocReason;
            WdfSpinLockRelease(devCtx->HwLock);

            WlanRemoveWifiPeerPassive(devCtx);
            WlanSetAdapterMediaStatePassive(devCtx, FALSE, 0ULL);

            if (entry->AssocSuccess) {
                uint8_t tlvBuf[64];
                size_t tlvLen = 0U;
                if (brcm_wdi_build_disassociation(entry->PeerBssid,
                                                  reason,
                                                  true,
                                                  tlvBuf,
                                                  sizeof(tlvBuf),
                                                  &tlvLen) == BRCM_OK) {
                    WlanSendWdiIndication(devCtx,
                                          WDI_INDICATION_DISASSOCIATION,
                                          entry->PortId,
                                          0U,
                                          NDIS_STATUS_SUCCESS,
                                          tlvBuf,
                                          (SIZE_T)tlvLen);
                }
            }
            WlanPublishDiagRegistryEx(devCtx, TRUE);
            break;
        }

        case APPLE_WLAN_WORK_SET_RADIO_STATE: {
            if (!entry->RadioOn) {
                WlanTeardownTxFlowRingSyncPassive(devCtx, APPLE_WLAN_FLOWRING_DELETE_WAIT_MS);
                WlanRemoveWifiPeerPassive(devCtx);
                WlanSetAdapterMediaStatePassive(devCtx, FALSE, 0ULL);
            }

            brcm_status_t rst = WlanSyncSetRadioState(devCtx, entry->RadioOn);
            BOOLEAN swOn = devCtx->RadioOn;

            uint8_t rbuf[16];
            size_t rlen = 0U;
            if (brcm_wdi_build_radio_status(devCtx->FwReady ? true : false,
                                            swOn ? true : false,
                                            rbuf,
                                            sizeof(rbuf),
                                            &rlen) == BRCM_OK) {
                WlanSendWdiIndication(devCtx, WDI_INDICATION_RADIO_STATUS,
                                      entry->PortId, 0U, NDIS_STATUS_SUCCESS,
                                      rbuf, (SIZE_T)rlen);
            }
            WlanSendWdiIndication(devCtx, WDI_TASK_SET_RADIO_STATE,
                                  entry->PortId, entry->TransactionId,
                                  (rst == BRCM_OK) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE,
                                  NULL, 0U);
            WlanPublishDiagRegistry(devCtx);
            break;
        }

        case APPLE_WLAN_WORK_ROAM: {
            int16_t fwSt = 0;
            brcm_status_t rst = WlanExecIoctlSync(devCtx, WlanSubmitReassoc, &entry->u.Connect,
                                                  APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            if (rst != BRCM_OK || fwSt != 0) {
                /* Graceful fallback to full serialized join when firmware rejects fast reassoc */
                rst = WlanExecConnectSequencePassive(devCtx, &entry->u.Connect);
            }
            if (rst != BRCM_OK) {
                WdfSpinLockAcquire(devCtx->HwLock);
                if (devCtx->ConnectTaskPending &&
                    devCtx->ActiveConnectTxId == entry->TransactionId) {
                    devCtx->ConnectTaskPending       = FALSE;
                    devCtx->ActiveConnectTxId        = 0U;
                    devCtx->ConnectTaskDeadlineTicks = 0ULL;
                }
                WdfSpinLockRelease(devCtx->HwLock);
                WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId,
                                      entry->TransactionId, NDIS_STATUS_FAILURE, NULL, 0U);
            }
            WlanPublishDiagRegistry(devCtx);
            break;
        }

        case APPLE_WLAN_WORK_SAE_IND: {
#ifdef WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED
            uint8_t *saeIndBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                            512U,
                                                            APPLE_WLAN_POOL_TAG);
            if (saeIndBuf != NULL) {
                size_t saeIndLen = 0U;
                const brcm_sae_auth_frame_t *rxPtr =
                    entry->u.SaeInd.HasRxFrame ? &entry->u.SaeInd.RxFrame : NULL;
                if (brcm_wdi_build_sae_auth_params_needed(entry->u.SaeInd.Bssid,
                                                          entry->u.SaeInd.IndType,
                                                          rxPtr,
                                                          entry->u.SaeInd.SaeStatus,
                                                          saeIndBuf,
                                                          512U,
                                                          &saeIndLen) == BRCM_OK) {
                    WlanSendWdiIndication(devCtx,
                                          WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED,
                                          entry->PortId,
                                          0U,
                                          NDIS_STATUS_SUCCESS,
                                          saeIndBuf,
                                          (SIZE_T)saeIndLen);
                }
                ExFreePoolWithTag(saeIndBuf, APPLE_WLAN_POOL_TAG);
            }
#endif
            break;
        }

        case APPLE_WLAN_WORK_SAE_AUTH_PARAMS: {
            NDIS_STATUS saeWdiSt = NDIS_STATUS_SUCCESS;
            UCHAR peerMac[6];
            UINT16 saeCs = 0U;
            WdfSpinLockAcquire(devCtx->HwLock);
            if (entry->u.Sae.has_bssid) {
                RtlCopyMemory(peerMac, entry->u.Sae.bssid, 6U);
            } else if (WlanDiagHasNonZeroMac(devCtx->SaePeerBssid)) {
                RtlCopyMemory(peerMac, devCtx->SaePeerBssid, 6U);
            } else {
                RtlCopyMemory(peerMac, devCtx->ConnectedBssid, 6U);
            }
            saeCs = (devCtx->SaeChanspec != 0U) ? devCtx->SaeChanspec : devCtx->ConnectedChanspec;
            WdfSpinLockRelease(devCtx->HwLock);

            int16_t fwSt = 0;
            if (entry->u.Sae.request_type == BRCM_WDI_SAE_REQ_COMMIT ||
                entry->u.Sae.request_type == BRCM_WDI_SAE_REQ_CONFIRM) {
                uint8_t *authFrame = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                                BRCM_SAE_MAX_FRAME_BYTES,
                                                                APPLE_WLAN_POOL_TAG);
                if (authFrame == NULL) {
                    saeWdiSt = NDIS_STATUS_RESOURCES;
                } else {
                    size_t authLen = 0U;
                    brcm_status_t bst = brcm_sae_build_auth_frame(&entry->u.Sae,
                                                                  authFrame,
                                                                  BRCM_SAE_MAX_FRAME_BYTES,
                                                                  &authLen);
                    if (bst == BRCM_OK && authLen > 0U) {
                        WLAN_MGMT_TX_ARG txArg;
                        txArg.Bssid    = peerMac;
                        txArg.Chanspec = saeCs;
                        txArg.DwellMs  = 200U;
                        txArg.Frame    = authFrame;
                        txArg.FrameLen = authLen;
                        brcm_status_t tst = WlanExecIoctlSync(devCtx, WlanSubmitMgmtTx, &txArg,
                                                              APPLE_WLAN_SYNC_IOCTL_MS, &fwSt,
                                                              NULL, 0U, NULL);
                        if (tst != BRCM_OK) {
                            saeWdiSt = NDIS_STATUS_FAILURE;
                        } else if (entry->u.Sae.request_type == BRCM_WDI_SAE_REQ_COMMIT) {
                            devCtx->SaeCommitSent++;
                        } else {
                            devCtx->SaeConfirmSent++;
                            /* Notify firmware external SAE auth succeeded so it advances to AssocReq */
                            WLAN_EXT_AUTH_ST_ARG extArg;
                            extArg.Bssid      = peerMac;
                            extArg.StatusCode = 0U;
                            extArg.PmkidOpt   = entry->u.Sae.has_pmkid ? entry->u.Sae.pmkid : NULL;
                            (void)WlanExecIoctlSync(devCtx, WlanSubmitExtAuthStatus, &extArg,
                                                    APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
                        }
                    } else {
                        saeWdiSt = NDIS_STATUS_INVALID_DATA;
                    }
                    ExFreePoolWithTag(authFrame, APPLE_WLAN_POOL_TAG);
                }
            } else {
                /* BRCM_WDI_SAE_REQ_FAILURE: abort firmware external auth and emit SAE status */
                WLAN_EXT_AUTH_ST_ARG extArg;
                extArg.Bssid      = peerMac;
                extArg.StatusCode = (entry->u.Sae.status_code != 0U)
                                        ? (uint16_t)(entry->u.Sae.status_code & 0xFFFFU)
                                        : 1U;
                extArg.PmkidOpt   = NULL;
                (void)WlanExecIoctlSync(devCtx, WlanSubmitExtAuthStatus, &extArg,
                                        APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
                devCtx->SaeInProgress = FALSE;
                devCtx->SaeStatusInds++;
#if defined(WDI_INDICATION_SAE_AUTH_STATUS) || defined(WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED)
                uint8_t stBuf[64];
                size_t stLen = 0U;
                if (brcm_wdi_build_sae_auth_status(peerMac,
                                                   (uint32_t)extArg.StatusCode,
                                                   stBuf, sizeof(stBuf), &stLen) == BRCM_OK) {
#ifdef WDI_INDICATION_SAE_AUTH_STATUS
                    UINT16 saeStatusMsgId = WDI_INDICATION_SAE_AUTH_STATUS;
#else
                    UINT16 saeStatusMsgId = WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED;
#endif
                    WlanSendWdiIndication(devCtx, saeStatusMsgId, entry->PortId, 0U,
                                          NDIS_STATUS_SUCCESS, stBuf, (SIZE_T)stLen);
                }
#endif
            }

            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, saeWdiSt);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            break;
        }

        case APPLE_WLAN_WORK_START_AP: {
            int16_t fwSt = 0;
            const brcm_softap_params_t *ap = &entry->u.SoftAp;
            if (!devCtx->RadioBroughtUp) {
                (void)WlanSyncSetRadioState(devCtx, TRUE);
            }
            WlanRemoveWifiPeerPassive(devCtx);
            WlanTeardownTxFlowRingSyncPassive(devCtx, APPLE_WLAN_FLOWRING_DELETE_WAIT_MS);

            brcm_status_t ast = WlanSyncIovarSetU32(devCtx, "ap", 1U, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
            if (ast == BRCM_OK) {
                uint32_t csVal = (ap->chanspec != 0U)
                                     ? (uint32_t)ap->chanspec
                                     : (uint32_t)brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U);
                (void)WlanSyncIovarSetU32(devCtx, "chanspec", csVal, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
                uint32_t bcnArg[2]  = { BRCM_WLC_SET_BCNPRD, (ap->beacon_period != 0U) ? ap->beacon_period : 100U };
                uint32_t dtimArg[2] = { BRCM_WLC_SET_DTIMPRD, (ap->dtim_period != 0U) ? ap->dtim_period : 1U };
                (void)WlanExecIoctlSync(devCtx, WlanSubmitRawIoctlU32, bcnArg,
                                        APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
                (void)WlanExecIoctlSync(devCtx, WlanSubmitRawIoctlU32, dtimArg,
                                        APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
                uint32_t wsecVal = ap->wsec;
                (void)WlanExecIoctlSync(devCtx, WlanSubmitSetWsec, &wsecVal,
                                        APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
                (void)WlanSyncIovarSetU32(devCtx, "wpa_auth", ap->wpa_auth, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
                (void)WlanSyncIovarSetU32(devCtx, "mfp", ap->mfp, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);

                uint8_t ssidBody[4U + BRCM_MSGBUF_MAX_SSID_LEN];
                RtlZeroMemory(ssidBody, sizeof(ssidBody));
                ssidBody[0] = (uint8_t)(ap->ssid_len & 0xFFU);
                if (ap->ssid_len > 0U && ap->ssid_len <= BRCM_MSGBUF_MAX_SSID_LEN) {
                    RtlCopyMemory(ssidBody + 4U, ap->ssid, ap->ssid_len);
                }
                (void)WlanSyncIovarSetBlob(devCtx, "ssid", ssidBody, sizeof(ssidBody),
                                           APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
                (void)WlanSyncIovarSetU32(devCtx, "bss", 1U, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);

                WdfSpinLockAcquire(devCtx->HwLock);
                devCtx->SoftApActive = TRUE;
                devCtx->ActiveSoftAp = *ap;
                WdfSpinLockRelease(devCtx->HwLock);
            }
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  (ast == BRCM_OK) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE,
                                  NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_STOP_AP: {
            int16_t fwSt = 0;
            uint32_t infraOn = 1U;
            (void)WlanSyncIovarSetU32(devCtx, "bss", 0U, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
            (void)WlanSyncIovarSetU32(devCtx, "ap", 0U, APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
            (void)WlanExecIoctlSync(devCtx, WlanSubmitSetInfra, &infraOn,
                                    APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            WdfSpinLockAcquire(devCtx->HwLock);
            devCtx->SoftApActive = FALSE;
            WdfSpinLockRelease(devCtx->HwLock);
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  NDIS_STATUS_SUCCESS, NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_SEND_AP_ASSOC_RESP: {
            int16_t fwSt = 0;
            brcm_status_t rst = BRCM_OK;
            if (entry->u.ApAssocResp.has_peer_mac) {
                rst = WlanExecIoctlSync(devCtx, WlanSubmitSendApAssocResp, &entry->u.ApAssocResp,
                                        APPLE_WLAN_SYNC_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            }
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  (rst == BRCM_OK) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE,
                                  NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_P2P_LISTEN: {
            int16_t fwSt = 0;
            const brcm_p2p_listen_params_t *lp = &entry->u.P2pListen;
            if (!devCtx->RadioBroughtUp && lp->listen_state != 0U) {
                (void)WlanSyncSetRadioState(devCtx, TRUE);
            }
            (void)WlanSyncIovarSetU32(devCtx, "p2p_disc", (lp->listen_state != 0U) ? 1U : 0U,
                                      APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
            uint8_t stateBuf[8];
            RtlZeroMemory(stateBuf, sizeof(stateBuf));
            stateBuf[0] = (lp->listen_state != 0U) ? 1U : 0U;
            uint16_t cs = (lp->chanspec != 0U)
                              ? lp->chanspec
                              : brcm_chanspec_encode(BRCM_WDI_BAND_ID_2400, 6U, 20U);
            uint16_t dw = (uint16_t)((lp->dwell_ms != 0U) ? lp->dwell_ms : 200U);
            stateBuf[2] = (uint8_t)(cs & 0xFFU);
            stateBuf[3] = (uint8_t)((cs >> 8) & 0xFFU);
            stateBuf[4] = (uint8_t)(dw & 0xFFU);
            stateBuf[5] = (uint8_t)((dw >> 8) & 0xFFU);
            (void)WlanSyncIovarSetBlob(devCtx, "p2p_state", stateBuf, sizeof(stateBuf),
                                       APPLE_WLAN_SYNC_IOCTL_MS, &fwSt);
            WdfSpinLockAcquire(devCtx->HwLock);
            devCtx->P2pListening = (lp->listen_state != 0U) ? TRUE : FALSE;
            WdfSpinLockRelease(devCtx->HwLock);
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  NDIS_STATUS_SUCCESS, NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_SEND_ACTION_FRAME: {
            int16_t fwSt = 0;
            brcm_status_t ast = WlanExecIoctlSync(devCtx, WlanSubmitSendActionFrame,
                                                  &entry->u.ActionFrame,
                                                  APPLE_WLAN_SYNC_IOCTL_MS, &fwSt,
                                                  NULL, 0U, NULL);
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  (ast == BRCM_OK) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE,
                                  NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_PNO_START: {
            int16_t fwSt = 0;
            const brcm_pno_params_t *pno = &entry->u.Pno;
            (void)WlanSyncIovarSetU32(devCtx, "pfn_clear", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            uint8_t cfg[20];
            RtlZeroMemory(cfg, sizeof(cfg));
            cfg[0] = 2U; /* version = 2 */
            uint32_t fastP = (pno->fast_scan_period_s != 0U) ? pno->fast_scan_period_s : 30U;
            uint32_t fastI = (pno->fast_scan_iterations != 0U) ? pno->fast_scan_iterations : 3U;
            uint32_t slowP = (pno->slow_scan_period_s != 0U) ? pno->slow_scan_period_s : 120U;
            uint32_t rssiU = (uint32_t)pno->min_rssi_dbm;
            RtlCopyMemory(cfg + 4U, &fastP, 4U);
            RtlCopyMemory(cfg + 8U, &fastI, 4U);
            RtlCopyMemory(cfg + 12U, &slowP, 4U);
            RtlCopyMemory(cfg + 16U, &rssiU, 4U);
            (void)WlanSyncIovarSetBlob(devCtx, "pfn_set", cfg, sizeof(cfg),
                                       APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            uint32_t lim = (pno->count <= BRCM_PNO_MAX_NETWORKS) ? pno->count : BRCM_PNO_MAX_NETWORKS;
            for (uint32_t i = 0U; i < lim; i++) {
                if (pno->networks[i].ssid_len == 0U ||
                    pno->networks[i].ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
                    continue;
                }
                uint8_t netBuf[40];
                RtlZeroMemory(netBuf, sizeof(netBuf));
                uint32_t sl = (uint32_t)pno->networks[i].ssid_len;
                RtlCopyMemory(netBuf + 0U, &sl, 4U);
                RtlCopyMemory(netBuf + 4U, pno->networks[i].ssid, pno->networks[i].ssid_len);
                (void)WlanSyncIovarSetBlob(devCtx, "pfn_add", netBuf, sizeof(netBuf),
                                           APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            }
            (void)WlanSyncIovarSetU32(devCtx, "pfn", 1U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            WdfSpinLockAcquire(devCtx->HwLock);
            devCtx->PnoActive  = TRUE;
            devCtx->ActivePno  = *pno;
            devCtx->ActiveWolMask |= BRCM_WOWL_PFN_FOUND;
            WdfSpinLockRelease(devCtx->HwLock);
            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, NDIS_STATUS_SUCCESS);
                entry->HeldRequest = WDF_NO_HANDLE;
            } else if (entry->TransactionId != 0U) {
                WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                      NDIS_STATUS_SUCCESS, NULL, 0U);
            }
            break;
        }

        case APPLE_WLAN_WORK_PNO_STOP: {
            int16_t fwSt = 0;
            (void)WlanSyncIovarSetU32(devCtx, "pfn", 0U, APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            WdfSpinLockAcquire(devCtx->HwLock);
            devCtx->PnoActive = FALSE;
            devCtx->ActiveWolMask &= ~((ULONG)BRCM_WOWL_PFN_FOUND);
            WdfSpinLockRelease(devCtx->HwLock);
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  NDIS_STATUS_SUCCESS, NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_WOL_ADD: {
            int16_t fwSt = 0;
            const brcm_wol_pattern_t *pat = &entry->u.WolPattern;
            WdfSpinLockAcquire(devCtx->HwLock);
            for (size_t i = 0U; i < BRCM_WOL_MAX_PATTERNS; i++) {
                if (!devCtx->WolPatterns[i].active ||
                    devCtx->WolPatterns[i].pattern_id == pat->pattern_id) {
                    devCtx->WolPatterns[i] = *pat;
                    break;
                }
            }
            if (pat->kind == BRCM_WOL_KIND_MAGIC) {
                devCtx->ActiveWolMask |= BRCM_WOWL_MAGIC_PKT;
            } else if (pat->kind == BRCM_WOL_KIND_IPV4_TCP_SYN ||
                       pat->kind == BRCM_WOL_KIND_IPV6_TCP_SYN) {
                devCtx->ActiveWolMask |= BRCM_WOWL_TCP_SYN;
            } else if (pat->kind == BRCM_WOL_KIND_EAPOL_REQ_ID) {
                devCtx->ActiveWolMask |= BRCM_WOWL_EAP_ID_REQ;
            } else {
                devCtx->ActiveWolMask |= BRCM_WOWL_NET_PATTERN;
            }
            WdfSpinLockRelease(devCtx->HwLock);
            if (pat->kind == BRCM_WOL_KIND_BITMAP) {
                (void)WlanExecIoctlSync(devCtx, WlanSubmitWolAddPattern, pat,
                                        APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            }
            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, NDIS_STATUS_SUCCESS);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            break;
        }

        case APPLE_WLAN_WORK_WOL_REMOVE: {
            int16_t fwSt = 0;
            uint32_t patId = entry->PatternId;
            WdfSpinLockAcquire(devCtx->HwLock);
            ULONG recomputedMask = devCtx->PnoActive ? (ULONG)BRCM_WOWL_PFN_FOUND : 0UL;
            for (size_t i = 0U; i < BRCM_WOL_MAX_PATTERNS; i++) {
                if (devCtx->WolPatterns[i].active &&
                    devCtx->WolPatterns[i].pattern_id == patId) {
                    devCtx->WolPatterns[i].active = false;
                }
                if (devCtx->WolPatterns[i].active) {
                    if (devCtx->WolPatterns[i].kind == BRCM_WOL_KIND_MAGIC) {
                        recomputedMask |= BRCM_WOWL_MAGIC_PKT;
                    } else if (devCtx->WolPatterns[i].kind == BRCM_WOL_KIND_IPV4_TCP_SYN ||
                               devCtx->WolPatterns[i].kind == BRCM_WOL_KIND_IPV6_TCP_SYN) {
                        recomputedMask |= BRCM_WOWL_TCP_SYN;
                    } else if (devCtx->WolPatterns[i].kind == BRCM_WOL_KIND_EAPOL_REQ_ID) {
                        recomputedMask |= BRCM_WOWL_EAP_ID_REQ;
                    } else {
                        recomputedMask |= BRCM_WOWL_NET_PATTERN;
                    }
                }
            }
            devCtx->ActiveWolMask = recomputedMask;
            WdfSpinLockRelease(devCtx->HwLock);
            (void)WlanExecIoctlSync(devCtx, WlanSubmitWolRemovePattern, &patId,
                                    APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, NDIS_STATUS_SUCCESS);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            break;
        }

        case APPLE_WLAN_WORK_SET_POWER_DX: {
            int16_t fwSt = 0;
            ULONG wolMask = 0UL;
            WdfSpinLockAcquire(devCtx->HwLock);
            wolMask = devCtx->ActiveWolMask;
            if (devCtx->Connected) {
                wolMask |= (ULONG)(BRCM_WOWL_DISASSOC | BRCM_WOWL_BCN_LOSS | BRCM_WOWL_GTK_FAILURE);
            }
            WdfSpinLockRelease(devCtx->HwLock);
            if (wolMask != 0UL) {
                (void)WlanSyncIovarSetU32(devCtx, "wowl", (uint32_t)wolMask,
                                          APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
                (void)WlanSyncIovarSetU32(devCtx, "wowl_activate", 1U,
                                          APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            }
            WdfSpinLockAcquire(devCtx->HwLock);
            devCtx->S0ixRetained = (devCtx->S0ixRetentionEnabled && devCtx->FwReady) ? TRUE : FALSE;
            WdfSpinLockRelease(devCtx->HwLock);
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  NDIS_STATUS_SUCCESS, NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_SET_POWER_D0: {
            int16_t fwSt = 0;
            if (devCtx->S0ixRetained) {
                if (brcm_msgbuf_check_s0ix_alive(&devCtx->MsgBuf)) {
                    (void)WlanSyncIovarSetU32(devCtx, "wowl_clear", 1U,
                                              APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
                    (void)WlanSyncIovarSetU32(devCtx, "wowl", 0U,
                                              APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
                    WlanApplyPowerSaveModeSync(devCtx, devCtx->PowerSaveMode);
                    WlanAckAndRearmMsiSerialized(devCtx);
                    devCtx->S0ixWarmResumes++;
                    devCtx->S0ixRetained = FALSE;

                    BOOLEAN restartTimer = FALSE;
                    NETPACKETQUEUE rxQ = WDF_NO_HANDLE;
                    WdfSpinLockAcquire(devCtx->HwLock);
                    restartTimer = (devCtx->Connected || devCtx->LinkUp ||
                                    devCtx->ScanTaskPending || devCtx->ConnectTaskPending)
                                       ? TRUE
                                       : FALSE;
                    if (!devCtx->RxQueueCancelled) {
                        rxQ = devCtx->RxQueue;
                    }
                    WdfSpinLockRelease(devCtx->HwLock);

                    if (restartTimer && devCtx->TaskWatchdogTimer != WDF_NO_HANDLE &&
                        !devCtx->DeviceQuiesced) {
                        ULONG pollMs = (InterlockedCompareExchange(&devCtx->MsiCount, 0, 0) > 0)
                                           ? APPLE_WLAN_DATAPATH_STALL_POLL_MS
                                           : APPLE_WLAN_DATAPATH_POLL_MS;
                        (void)WdfTimerStart(devCtx->TaskWatchdogTimer,
                                            WDF_REL_TIMEOUT_IN_MS(pollMs));
                    }
                    WlanNotifyAllTxQueues(devCtx);
                    if (rxQ != WDF_NO_HANDLE) {
                        NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
                    }
                } else {
                    /* PCIe link dropped or FW halted during Dx: clean disconnect + cold reload */
                    WlanHandleS0ixColdFallbackPassive(devCtx, FALSE);
                }
            }
            WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                  NDIS_STATUS_SUCCESS, NULL, 0U);
            break;
        }

        case APPLE_WLAN_WORK_SET_PM: {
            WlanApplyPowerSaveModeSync(devCtx, entry->PmMode);
            if (entry->HeldRequest != WDF_NO_HANDLE) {
                WlanCompleteHeldWdiRequest(entry->HeldRequest, NDIS_STATUS_SUCCESS);
                entry->HeldRequest = WDF_NO_HANDLE;
            }
            break;
        }

        case APPLE_WLAN_WORK_ABORT_SCAN: {
            uint8_t scanVer = (devCtx->NegotiatedScanVer >= BRCM_ESCAN_REQ_VERSION_V1 &&
                               devCtx->NegotiatedScanVer <= BRCM_ESCAN_REQ_VERSION_V4)
                                  ? devCtx->NegotiatedScanVer
                                  : ((devCtx->BrcmDev.chip_id == BRCM_CHIP_ID_4388)
                                         ? BRCM_ESCAN_REQ_VERSION_V4
                                         : BRCM_ESCAN_REQ_VERSION_V2);
            WLAN_ESCAN_ABORT_ARG abortArg;
            abortArg.SyncId  = entry->ScanSyncId;
            abortArg.ScanVer = scanVer;
            int16_t fwSt = 0;
            (void)WlanExecIoctlSync(devCtx, WlanSubmitEscanAbort, &abortArg,
                                    APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt, NULL, 0U, NULL);
            if (entry->MsgId != 0U && entry->TransactionId != 0U) {
                WlanSendWdiIndication(devCtx, entry->MsgId, entry->PortId, entry->TransactionId,
                                      NDIS_STATUS_SUCCESS, NULL, 0U);
            }
            break;
        }

        case APPLE_WLAN_WORK_ROAM_SYNC: {
            UCHAR newBssid[6];
            UINT8 chan = 0U;
            INT16 rssi = -55;
            BOOLEAN stillConn = FALSE;
            RtlZeroMemory(newBssid, sizeof(newBssid));

            WdfSpinLockAcquire(devCtx->HwLock);
            stillConn = devCtx->Connected;
            if (WlanDiagHasNonZeroMac(entry->PeerBssid)) {
                RtlCopyMemory(newBssid, entry->PeerBssid, 6U);
            } else {
                RtlCopyMemory(newBssid, devCtx->ConnectedBssid, 6U);
            }
            chan = devCtx->ConnectedChannel;
            rssi = (devCtx->ConnectedRssi != 0) ? devCtx->ConnectedRssi : -55;
            WdfSpinLockRelease(devCtx->HwLock);

            if (stillConn && WlanDiagHasNonZeroMac(newBssid)) {
                WlanTeardownTxFlowRingSyncPassive(devCtx, APPLE_WLAN_FLOWRING_DELETE_WAIT_MS);
                WlanApplyPowerSaveModeSync(devCtx, devCtx->PowerSaveMode);
                (void)WlanEnsureTxFlowRingSyncPassive(devCtx);
                WlanAddWifiPeerPassive(devCtx, newBssid);
                WlanEmitLinkStateChangePassive(devCtx, entry->PortId, TRUE, newBssid, chan, rssi);
                NETPACKETQUEUE rxQ = WDF_NO_HANDLE;
                WdfSpinLockAcquire(devCtx->HwLock);
                if (!devCtx->RxQueueCancelled) {
                    rxQ = devCtx->RxQueue;
                }
                WdfSpinLockRelease(devCtx->HwLock);
                WlanNotifyAllTxQueues(devCtx);
                if (rxQ != WDF_NO_HANDLE) {
                    NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
                }
            }
            break;
        }

        default:
            break;
        }
    }

    (void)KeReleaseMutex(&devCtx->WorkDrainMutex, FALSE);
}

VOID AppleWlanBtOnPnpDeviceStarted(VOID)
{
    (void)InterlockedIncrement(&g_AppleWlanBtStartedDevices);
}

_Use_decl_annotations_
VOID AppleWlanBtOnPnpDeviceStopped(VOID)
{
    if (InterlockedDecrement(&g_AppleWlanBtStartedDevices) == 0) {
        AppleWlanDiagDeleteControlDevice();
        if (g_WlanOwnsBtDiag) {
            AppleBtDiagDeleteControlDevice();
        }
    }
}

_Use_decl_annotations_
NTSTATUS AppleWlanDiagEnsureControlDevice(WDFDRIVER Driver)
{
    if (g_WlanDiagLock == WDF_NO_HANDLE) {
        return STATUS_DEVICE_NOT_READY;
    }

    (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
    if (g_WlanDiagDevice != WDF_NO_HANDLE) {
        WdfWaitLockRelease(g_WlanDiagLock);
        return STATUS_SUCCESS;
    }

    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    DECLARE_CONST_UNICODE_STRING(ntName, APPLE_WLAN_DIAG_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, APPLE_WLAN_DIAG_DOS_DEVICE_NAME);

    PWDFDEVICE_INIT ctrlInit = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (ctrlInit == NULL) {
        WdfWaitLockRelease(g_WlanDiagLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(ctrlInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(ctrlInit, WdfDeviceIoBuffered);
    WdfDeviceInitSetCharacteristics(ctrlInit, FILE_DEVICE_SECURE_OPEN, FALSE);

    NTSTATUS status = WdfDeviceInitAssignName(ctrlInit, &ntName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(ctrlInit);
        WdfWaitLockRelease(g_WlanDiagLock);
        return status;
    }

    WDFDEVICE ctrlDevice = WDF_NO_HANDLE;
    status = WdfDeviceCreate(&ctrlInit, WDF_NO_OBJECT_ATTRIBUTES, &ctrlDevice);
    if (!NT_SUCCESS(status)) {
        if (ctrlInit != NULL) {
            WdfDeviceInitFree(ctrlInit);
        }
        WdfWaitLockRelease(g_WlanDiagLock);
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(ctrlDevice, &dosName);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDevice);
        WdfWaitLockRelease(g_WlanDiagLock);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = AppleWlanDiagEvtIoDeviceControl;

    status = WdfIoQueueCreate(ctrlDevice, &qCfg, &qAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDevice);
        WdfWaitLockRelease(g_WlanDiagLock);
        return status;
    }

    WdfControlFinishInitializing(ctrlDevice);
    g_WlanDiagDevice = ctrlDevice;
    WdfWaitLockRelease(g_WlanDiagLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleWlanDiagInit(WDFDRIVER Driver)
{
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = Driver;

    NTSTATUS status = WdfWaitLockCreate(&lockAttrs, &g_WlanDiagLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = AppleWlanDiagEnsureControlDevice(Driver);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: Failed to create %ws control device (status=0x%08X)\n",
                   APPLE_WLAN_DIAG_DOS_DEVICE_NAME, status);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleWlanDiagDeleteControlDevice(VOID)
{
    WDFDEVICE ctrlDev = WDF_NO_HANDLE;

    if (g_WlanDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        g_ActiveWlanDevCtx = NULL;
        ctrlDev = g_WlanDiagDevice;
        g_WlanDiagDevice = WDF_NO_HANDLE;
        WdfWaitLockRelease(g_WlanDiagLock);
    }

    if (ctrlDev != WDF_NO_HANDLE) {
        WdfObjectDelete(ctrlDev);
    }
}

_Use_decl_annotations_
VOID AppleWlanDiagDriverUnload(VOID)
{
    AppleWlanDiagDeleteControlDevice();
    g_ActiveWlanDevCtx = NULL;
    g_WlanDiagDevice   = WDF_NO_HANDLE;
    g_WlanDiagLock     = WDF_NO_HANDLE;
}

_Use_decl_annotations_
VOID AppleWlanDiagEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    if (g_WlanDiagLock == WDF_NO_HANDLE) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_WLAN_DIAG_STATUS: {
        PAPPLE_WLAN_DIAG_STATUS_OUT out = NULL;
        NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(*out),
                                                         (PVOID *)&out,
                                                         NULL);
        if (!NT_SUCCESS(status) || out == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }

        RtlZeroMemory(out, sizeof(*out));
        out->version = APPLE_WLAN_DIAG_VERSION;

        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        PAPPLE_WLAN_DEVICE_CONTEXT devCtx = g_ActiveWlanDevCtx;
        if (devCtx == NULL) {
            out->last_error = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        } else {
            if (devCtx->FwReady && devCtx->MsgBuf.initialized && !devCtx->DeviceQuiesced) {
                WlanDiagQueryMacIfNeeded(devCtx);
            }

            WdfSpinLockAcquire(devCtx->HwLock);
            BOOLEAN fwBooted = (devCtx->FwReady ||
                                devCtx->FwDiag.state == BRCM_FW_STATE_READY ||
                                devCtx->FwDiag.state == BRCM_FW_STATE_READY_NO_CLM)
                                   ? TRUE
                                   : FALSE;
            out->vendor_id        = devCtx->VendorId;
            out->device_id        = devCtx->DeviceId;
            out->chip_id          = devCtx->BrcmDev.chip_id;
            out->fw_loaded        = (uint8_t)(fwBooted ? 1U : 0U);
            out->nvram_loaded     = (uint8_t)(fwBooted ? 1U : 0U);
            out->clm_loaded       = (uint8_t)(devCtx->ClmUploaded ? 1U : 0U);
            out->txcap_loaded     = (uint8_t)(devCtx->TxCapUploaded ? 1U : 0U);
            out->msgbuf_ready     = (uint8_t)(devCtx->MsgBuf.initialized ? 1U : 0U);
            out->radio_up         = (uint8_t)((devCtx->FwReady && devCtx->RadioOn) ? 1U : 0U);
            RtlCopyMemory(out->mac_addr, devCtx->MacAddress, 6U);
            out->cached_bss_count = devCtx->BssCache.count;
            out->last_error       = (int32_t)devCtx->FwLoadStatus;
            WdfSpinLockRelease(devCtx->HwLock);

            WlanPublishDiagRegistry(devCtx);
        }
        WdfWaitLockRelease(g_WlanDiagLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    case IOCTL_APPLE_WLAN_DIAG_SCAN: {
        PAPPLE_WLAN_DIAG_SCAN_OUT out = NULL;
        NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(*out),
                                                         (PVOID *)&out,
                                                         NULL);
        if (!NT_SUCCESS(status) || out == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }

        RtlZeroMemory(out, sizeof(*out));

        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        PAPPLE_WLAN_DEVICE_CONTEXT devCtx = g_ActiveWlanDevCtx;
        if (devCtx == NULL) {
            out->status = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        } else if (!devCtx->FwReady || !devCtx->MsgBuf.initialized ||
                   devCtx->RxSlabVa == NULL || devCtx->DeviceQuiesced) {
            out->status = (int32_t)(NT_SUCCESS(devCtx->FwLoadStatus)
                                        ? STATUS_DEVICE_NOT_READY
                                        : devCtx->FwLoadStatus);
        } else {
            brcm_scan_params_t scan;
            brcm_memzero(&scan, sizeof(scan));
            scan.scan_type      = 0U; /* Active scan across all regulatory channels */
            scan.active_time_ms = 40U;

            /* Strictly serialized radio UP (mpc=0 -> WLC_UP -> event_msgs) before escan */
            if (!devCtx->RadioBroughtUp) {
                (void)WlanSyncSetRadioState(devCtx, TRUE);
            }

            uint16_t syncId = 0U;
            WlanEnsureBssCachePrevPassive(devCtx);
            WdfSpinLockAcquire(devCtx->HwLock);
            WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);
            devCtx->NextScanSyncId++;
            if (devCtx->NextScanSyncId == 0U) {
                devCtx->NextScanSyncId = 1U;
            }
            syncId = devCtx->NextScanSyncId;
            WlanMergeBssCacheIntoPrevLocked(devCtx);
            brcm_bss_cache_reset(&devCtx->BssCache, syncId);
            devCtx->LastIndicatedBssCount = 0U;
            WdfSpinLockRelease(devCtx->HwLock);

            int16_t fwSt = 0;
            brcm_status_t st = WlanExecEscanWithNegotiation(devCtx, &scan, syncId, &fwSt);

            if (st != BRCM_OK) {
                out->status = (int32_t)BrcmStatusToNtStatus(st);
            } else if (fwSt != 0) {
                out->status = (int32_t)STATUS_IO_DEVICE_ERROR;
            } else {
                BOOLEAN scanComplete = FALSE;
                BOOLEAN aborted = FALSE;
                ULONGLONG deadlineTicks = KeQueryInterruptTime() +
                                          ((ULONGLONG)APPLE_WLAN_DIAG_SCAN_TIMEOUT_MS * 10000ULL);

                while (KeQueryInterruptTime() < deadlineTicks) {
                    if (InterlockedCompareExchange(&devCtx->DiagStopping, 0, 0) != 0 ||
                        !devCtx->FwReady || devCtx->DeviceQuiesced) {
                        aborted = TRUE;
                        break;
                    }

                    WdfSpinLockAcquire(devCtx->HwLock);
                    WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);
                    if (devCtx->RxQueue == WDF_NO_HANDLE) {
                        WlanDiagPumpRxLocked(devCtx);
                    }
                    scanComplete = devCtx->BssCache.scan_complete ? TRUE : FALSE;
                    WdfSpinLockRelease(devCtx->HwLock);

                    if (scanComplete) {
                        break;
                    }
                    WlanDiagSleepMs(10U);
                }

                WdfSpinLockAcquire(devCtx->HwLock);
                uint32_t copied = 0U;
                for (uint32_t i = 0U;
                     i < devCtx->BssCache.count && i < BRCM_MAX_SCAN_BSSS &&
                     copied < APPLE_WLAN_DIAG_MAX_BSSS;
                     i++) {
                    const brcm_bss_entry_t *src = &devCtx->BssCache.entries[i];
                    if (!src->valid) {
                        continue;
                    }
                    PAPPLE_WLAN_DIAG_BSS_ENTRY dst = &out->bss[copied];
                    RtlCopyMemory(dst->bssid, src->bssid, 6U);
                    uint8_t sLen = (src->ssid_len > 32U) ? 32U : src->ssid_len;
                    dst->ssid_len = sLen;
                    if (sLen > 0U) {
                        RtlCopyMemory(dst->ssid, src->ssid, sLen);
                    }
                    dst->rssi           = src->rssi;
                    dst->channel        = (uint16_t)src->channel;
                    dst->security_flags = WlanDiagParseSecurityFlags(src);
                    copied++;
                }
                out->bss_count = copied;
                scanComplete = devCtx->BssCache.scan_complete ? TRUE : FALSE;
                WdfSpinLockRelease(devCtx->HwLock);

                if (aborted) {
                    out->status = (int32_t)STATUS_CANCELLED;
                } else if (scanComplete || copied > 0U) {
                    out->status = (int32_t)STATUS_SUCCESS;
                } else {
                    out->status = (int32_t)STATUS_IO_TIMEOUT;
                }
            }
            WlanPublishDiagRegistry(devCtx);
        }
        WdfWaitLockRelease(g_WlanDiagLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    case IOCTL_APPLE_WLAN_DIAG_CONNECT: {
        PAPPLE_WLAN_DIAG_CONNECT_IN in = NULL;
        PAPPLE_WLAN_DIAG_CONNECT_OUT out = NULL;
        NTSTATUS status = WdfRequestRetrieveInputBuffer(Request,
                                                        sizeof(*in),
                                                        (PVOID *)&in,
                                                        NULL);
        if (!NT_SUCCESS(status) || in == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(Request,
                                                sizeof(*out),
                                                (PVOID *)&out,
                                                NULL);
        if (!NT_SUCCESS(status) || out == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_INVALID_BUFFER_SIZE : status);
            return;
        }

        /* Copy input before zeroing output because METHOD_BUFFERED aliases both pointers! */
        APPLE_WLAN_DIAG_CONNECT_IN reqIn;
        RtlCopyMemory(&reqIn, in, sizeof(reqIn));
        RtlZeroMemory(out, sizeof(*out));

        if (reqIn.ssid_len == 0U || reqIn.ssid_len > BRCM_MSGBUF_MAX_SSID_LEN) {
            out->status = (int32_t)STATUS_INVALID_PARAMETER;
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
            return;
        }

        ULONG timeoutMs = (reqIn.timeout_ms == 0U) ? APPLE_WLAN_DIAG_CONN_TIMEOUT_MS : reqIn.timeout_ms;
        if (timeoutMs > APPLE_WLAN_DIAG_CONN_MAX_MS) {
            timeoutMs = APPLE_WLAN_DIAG_CONN_MAX_MS;
        }

        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        PAPPLE_WLAN_DEVICE_CONTEXT devCtx = g_ActiveWlanDevCtx;
        if (devCtx == NULL) {
            out->status = (int32_t)STATUS_DEVICE_NOT_CONNECTED;
        } else if (!devCtx->FwReady || !devCtx->MsgBuf.initialized || devCtx->DeviceQuiesced) {
            out->status = (int32_t)(NT_SUCCESS(devCtx->FwLoadStatus)
                                        ? STATUS_DEVICE_NOT_READY
                                        : devCtx->FwLoadStatus);
        } else {
            brcm_connect_params_t *conn = &devCtx->DiagConnectScratch;
            brcm_memzero(conn, sizeof(*conn));
            conn->ssid_len = (uint8_t)reqIn.ssid_len;
            RtlCopyMemory(conn->ssid, reqIn.ssid, conn->ssid_len);
            conn->ifidx = 0U;
            if (reqIn.auth_open != 0U) {
                conn->wsec      = BRCM_WSEC_NONE;
                conn->wpa_auth  = BRCM_WPA_AUTH_DISABLED;
                conn->mfp       = BRCM_MFP_NONE;
                conn->auth_mode = BRCM_AUTH_OPEN;
            }

            UINT8  matchedChannel = 0U;
            INT16  matchedRssi    = 0;

            WdfSpinLockAcquire(devCtx->HwLock);
            WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);

            /* Match strongest cached BSS with requested SSID if already scanned */
            BOOLEAN foundBss = FALSE;
            for (uint32_t i = 0U; i < devCtx->BssCache.count && i < BRCM_MAX_SCAN_BSSS; i++) {
                const brcm_bss_entry_t *e = &devCtx->BssCache.entries[i];
                if (!e->valid || e->ssid_len != conn->ssid_len) {
                    continue;
                }
                if (brcm_memcmp(e->ssid, conn->ssid, conn->ssid_len) == 0) {
                    if (!foundBss || e->rssi > matchedRssi) {
                        foundBss        = TRUE;
                        matchedRssi     = e->rssi;
                        matchedChannel  = e->channel;
                        conn->has_bssid = true;
                        conn->chanspec  = e->chanspec;
                        RtlCopyMemory(conn->bssid, e->bssid, 6U);
                    }
                }
            }

            devCtx->Connected        = FALSE;
            devCtx->LinkUp           = FALSE;
            devCtx->AssocFailed      = FALSE;
            devCtx->AssocStatus      = 0U;
            devCtx->EventsSeen       = 0U;
            devCtx->ConnectedChannel = matchedChannel;
            devCtx->ConnectedRssi    = matchedRssi;
            RtlZeroMemory(devCtx->ConnectedBssid, sizeof(devCtx->ConnectedBssid));
            if (foundBss) {
                RtlCopyMemory(devCtx->ConnectedBssid, conn->bssid, 6U);
            }
            WdfSpinLockRelease(devCtx->HwLock);

            /* Strictly serialized 1-IOCTL-at-a-time join sequence (no pipelining) */
            brcm_status_t st = WlanExecConnectSequencePassive(devCtx, conn);
            WlanPublishDiagRegistry(devCtx);

            if (st != BRCM_OK) {
                out->status = (int32_t)BrcmStatusToNtStatus(st);
            } else {
                BOOLEAN aborted = FALSE;
                BOOLEAN done    = FALSE;
                ULONGLONG deadlineTicks = KeQueryInterruptTime() +
                                          ((ULONGLONG)timeoutMs * 10000ULL);
                while (KeQueryInterruptTime() < deadlineTicks) {
                    if (InterlockedCompareExchange(&devCtx->DiagStopping, 0, 0) != 0 ||
                        !devCtx->FwReady || devCtx->DeviceQuiesced) {
                        aborted = TRUE;
                        break;
                    }

                    WdfSpinLockAcquire(devCtx->HwLock);
                    WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);
                    if (devCtx->RxQueue == WDF_NO_HANDLE) {
                        WlanDiagPumpRxLocked(devCtx);
                    }
                    if ((devCtx->Connected && devCtx->LinkUp) || devCtx->AssocFailed) {
                        done = TRUE;
                    }
                    WdfSpinLockRelease(devCtx->HwLock);

                    if (done) {
                        WlanKickWorkItem(devCtx);
                        break;
                    }
                    WlanDiagSleepMs(10U);
                }
                if (!aborted) {
                    WlanKickWorkItem(devCtx);
                }

                WdfSpinLockAcquire(devCtx->HwLock);
                BOOLEAN isConn = (devCtx->Connected || devCtx->LinkUp) ? TRUE : FALSE;
                out->connected    = (uint8_t)(isConn ? 1U : 0U);
                RtlCopyMemory(out->bssid, devCtx->ConnectedBssid, 6U);
                out->channel      = devCtx->ConnectedChannel;
                out->rssi_dbm     = devCtx->ConnectedRssi;
                out->assoc_status = devCtx->AssocStatus;
                out->events_seen  = devCtx->EventsSeen;
                BOOLEAN assocFail = devCtx->AssocFailed;
                WdfSpinLockRelease(devCtx->HwLock);

                if (aborted) {
                    out->status = (int32_t)STATUS_CANCELLED;
                } else if (isConn) {
                    out->status = (int32_t)STATUS_SUCCESS;
                } else if (assocFail) {
                    out->status = (int32_t)STATUS_CONNECTION_REFUSED;
                } else {
                    out->status = (int32_t)STATUS_IO_TIMEOUT;
                }
            }
        }
        WdfWaitLockRelease(g_WlanDiagLock);

        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}

/* ==========================================================================
 * WDK -> Freestanding Core Bus Operations Glue
 * ========================================================================== */

static uint32_t WlanBusBar0Read32(void *ctx, uint32_t offset)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar0.VirtBase == NULL ||
        devCtx->Bar0.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar0.Length - sizeof(ULONG))) {
        return 0xFFFFFFFFU;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar0.VirtBase + offset));
}

static void WlanBusBar0Write32(void *ctx, uint32_t offset, uint32_t val)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar0.VirtBase == NULL ||
        devCtx->Bar0.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar0.Length - sizeof(ULONG))) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar0.VirtBase + offset), val);
}

static uint32_t WlanBusBar2Read32(void *ctx, uint32_t offset)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar2.VirtBase == NULL ||
        devCtx->Bar2.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar2.Length - sizeof(ULONG))) {
        return 0xFFFFFFFFU;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset));
}

static void WlanBusBar2Write32(void *ctx, uint32_t offset, uint32_t val)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    if (devCtx->Bar2.VirtBase == NULL ||
        devCtx->Bar2.Length < sizeof(ULONG) ||
        offset > (devCtx->Bar2.Length - sizeof(ULONG))) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset), val);
}

static void WlanBusBar2ReadBlock(void *ctx, uint32_t offset, void *dst, size_t len)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    if (len == 0U) {
        return;
    }
    if (devCtx->Bar2.VirtBase == NULL || dst == NULL ||
        len > (size_t)devCtx->Bar2.Length ||
        (size_t)offset > ((size_t)devCtx->Bar2.Length - len)) {
        return;
    }

    /* Use strictly 32-bit aligned MMIO transfers on ARM64 PCIe BAR2 Device-nGnRE memory */
    PUCHAR dstBytes = (PUCHAR)dst;
    SIZE_T pos = 0U;
    if ((offset & 3U) == 0U) {
        while (pos + 4U <= len) {
            ULONG w = READ_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset + pos));
            brcm_put_le32(dstBytes + pos, (uint32_t)w);
            pos += 4U;
        }
        if (pos < len && ((size_t)offset + pos + 4U) <= (size_t)devCtx->Bar2.Length) {
            ULONG w = READ_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset + pos));
            UCHAR tail[4];
            brcm_put_le32(tail, (uint32_t)w);
            for (SIZE_T i = 0U; i < (len - pos); i++) {
                dstBytes[pos + i] = tail[i];
            }
            pos = len;
        }
    }
    if (pos < len) {
        READ_REGISTER_BUFFER_UCHAR(devCtx->Bar2.VirtBase + offset + pos,
                                   dstBytes + pos,
                                   (ULONG)(len - pos));
    }
}

static void WlanBusBar2WriteBlock(void *ctx, uint32_t offset, const void *src, size_t len)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    if (len == 0U) {
        return;
    }
    if (devCtx->Bar2.VirtBase == NULL || src == NULL ||
        len > (size_t)devCtx->Bar2.Length ||
        (size_t)offset > ((size_t)devCtx->Bar2.Length - len)) {
        return;
    }

    /*
     * Use strictly 32-bit aligned MMIO transfers on ARM64 PCIe BAR2 Device-nGnRE memory
     * regardless of host source buffer alignment (avoids 8-bit strb hazards on Apple APCIE
     * for unaligned stack buffers and odd-length Apple firmware images such as 1,782,341B).
     */
    const UCHAR *srcBytes = (const UCHAR *)src;
    SIZE_T pos = 0U;
    if ((offset & 3U) == 0U) {
        while (pos + 4U <= len) {
            ULONG w = (ULONG)brcm_get_le32(srcBytes + pos);
            WRITE_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset + pos), w);
            pos += 4U;
        }
        if (pos < len && ((size_t)offset + pos + 4U) <= (size_t)devCtx->Bar2.Length) {
            /* Zero-pad <4-byte firmware/RAM tail without issuing a non-posted BAR2 read
             * (matches brcm_tcm_write; avoids external abort on warm PnP restart after
             * ~1.85 MiB of posted BAR2 writes on BCM4388C2). */
            UCHAR tail[4] = { 0U, 0U, 0U, 0U };
            for (SIZE_T i = 0U; i < (len - pos); i++) {
                tail[i] = srcBytes[pos + i];
            }
            WRITE_REGISTER_ULONG((volatile ULONG *)(devCtx->Bar2.VirtBase + offset + pos),
                                 (ULONG)brcm_get_le32(tail));
            pos = len;
        }
    }
    if (pos < len) {
        WRITE_REGISTER_BUFFER_UCHAR(devCtx->Bar2.VirtBase + offset + pos,
                                    (PUCHAR)(uintptr_t)(srcBytes + pos),
                                    (ULONG)(len - pos));
    }
}

static VOID WlanEnsurePciCommandEnabled(_In_ PAPPLE_WLAN_DEVICE_CONTEXT devCtx)
{
    if (!devCtx->HasPciBusIf || devCtx->PciBusIf.GetBusData == NULL ||
        devCtx->PciBusIf.SetBusData == NULL) {
        return;
    }

    USHORT cmd = 0U;
    ULONG got = devCtx->PciBusIf.GetBusData(devCtx->PciBusIf.Context,
                                            PCI_WHICHSPACE_CONFIG,
                                            &cmd,
                                            0x04U,
                                            sizeof(cmd));
    if (got != sizeof(cmd) || cmd == 0xFFFFU) {
        return;
    }

    const USHORT want = (USHORT)(PCI_ENABLE_MEMORY_SPACE | PCI_ENABLE_BUS_MASTER);
    if ((cmd & want) != want) {
        USHORT updated = (USHORT)(cmd | want);
        (void)devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context,
                                          PCI_WHICHSPACE_CONFIG,
                                          &updated,
                                          0x04U,
                                          sizeof(updated));
    }
}

static uint32_t WlanBusCfgRead32(void *ctx, uint32_t offset)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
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

static void WlanBusCfgWrite32(void *ctx, uint32_t offset, uint32_t val)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)ctx;
    ULONG value = val;
    if (!devCtx->HasPciBusIf || devCtx->PciBusIf.SetBusData == NULL) {
        return;
    }
    (void)devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context,
                                      PCI_WHICHSPACE_CONFIG,
                                      &value,
                                      offset,
                                      sizeof(value));
}

static void WlanBusBarrier(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    /* Full system DSB on ARM64 ensures Normal-memory DMA ring/descriptor writes reach
     * outer-shareable PCIe coherency point BEFORE Device-nGnRE doorbell MMIO writes. */
#if defined(_M_ARM64) && defined(_ARM64_BARRIER_SY)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static void WlanBusStallUs(void *ctx, uint32_t us)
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

static ULONG WlanFindPciCapOffset(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx, _In_ UCHAR TargetCapId)
{
    ULONG capOff = WlanBusCfgRead32(DevCtx, 0x34U) & 0xFCU;
    for (ULONG hops = 0U; hops < 48U && capOff >= 0x40U && capOff < 0x100U; hops++) {
        ULONG hdr = WlanBusCfgRead32(DevCtx, capOff);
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

static VOID WlanPublishTrapConsoleSnapshot(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !DevCtx->MsgBuf.initialized || DevCtx->SharedInfo.console_addr == 0U) {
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

    DECLARE_CONST_UNICODE_STRING(uTrapCon, L"WlanLastTrapConsole");
    char *asciiCon = (char *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             APPLE_WLAN_FW_CONSOLE_BYTES,
                                             APPLE_WLAN_POOL_TAG);
    WCHAR *wideCon = (WCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                              APPLE_WLAN_FW_CONSOLE_BYTES * sizeof(WCHAR),
                                              APPLE_WLAN_POOL_TAG);
    if (asciiCon != NULL && wideCon != NULL) {
        size_t n = brcm_msgbuf_read_console(&DevCtx->MsgBuf,
                                            asciiCon,
                                            APPLE_WLAN_FW_CONSOLE_BYTES);
        if (n >= APPLE_WLAN_FW_CONSOLE_BYTES) {
            n = APPLE_WLAN_FW_CONSOLE_BYTES - 1U;
        }
        for (size_t i = 0U; i < n; i++) {
            wideCon[i] = (WCHAR)(UCHAR)asciiCon[i];
        }
        wideCon[n] = L'\0';
        UNICODE_STRING uConVal;
        uConVal.Buffer        = wideCon;
        uConVal.Length        = (USHORT)(n * sizeof(WCHAR));
        uConVal.MaximumLength = (USHORT)((n + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uTrapCon, &uConVal);
    }
    if (wideCon != NULL) {
        ExFreePoolWithTag(wideCon, APPLE_WLAN_POOL_TAG);
    }
    if (asciiCon != NULL) {
        ExFreePoolWithTag(asciiCon, APPLE_WLAN_POOL_TAG);
    }

    WdfRegistryClose(regKey);
}

static VOID WlanPublishDiagRegistryEx(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ForceFlush)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (!ForceFlush && !DevCtx->DiagRegistryEnabled) {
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

    DECLARE_CONST_UNICODE_STRING(uSharedVer,   L"WlanSharedVer");
    DECLARE_CONST_UNICODE_STRING(uSharedFlags, L"WlanSharedFlags");
    DECLARE_CONST_UNICODE_STRING(uRingInfo,    L"WlanRingInfoAddr");
    DECLARE_CONST_UNICODE_STRING(uIoctlSent,   L"WlanIoctlSent");
    DECLARE_CONST_UNICODE_STRING(uIoctlResp,   L"WlanIoctlResp");
    DECLARE_CONST_UNICODE_STRING(uLastIoctl,   L"WlanLastIoctlErr");
    DECLARE_CONST_UNICODE_STRING(uDmaLo,       L"WlanDmaIovaLo");
    DECLARE_CONST_UNICODE_STRING(uDmaHi,       L"WlanDmaIovaHi");
    DECLARE_CONST_UNICODE_STRING(uPciCmd,      L"WlanPciCmd");
    DECLARE_CONST_UNICODE_STRING(uMsgBufErr,   L"WlanMsgBufErr");
    DECLARE_CONST_UNICODE_STRING(uH2dCtrlIdx,  L"WlanH2dCtrlIdx");
    DECLARE_CONST_UNICODE_STRING(uD2hCtrlIdx,  L"WlanD2hCtrlIdx");
    DECLARE_CONST_UNICODE_STRING(uMsiCount,    L"WlanMsiCount");
    DECLARE_CONST_UNICODE_STRING(uMsiCtl,      L"WlanMsiCtl");
    DECLARE_CONST_UNICODE_STRING(uMsiAddrLo,   L"WlanMsiAddrLo");
    DECLARE_CONST_UNICODE_STRING(uMsiData,     L"WlanMsiData");
    DECLARE_CONST_UNICODE_STRING(uWdiCnt,      L"WlanWdiCmdCount");
    DECLARE_CONST_UNICODE_STRING(uLastWdi,     L"WlanLastWdiMsgId");
    DECLARE_CONST_UNICODE_STRING(uFlags,       L"WlanFlags");
    DECLARE_CONST_UNICODE_STRING(uFwConsole,   L"WlanFwConsole");
    DECLARE_CONST_UNICODE_STRING(uDartMode,    L"WlanDartMode");
    DECLARE_CONST_UNICODE_STRING(uDartErr,     L"WlanDartErr");
    DECLARE_CONST_UNICODE_STRING(uDartErrAddr, L"WlanDartErrAddr");
    DECLARE_CONST_UNICODE_STRING(uDartTcrTtbr, L"WlanDartTcrTtbr");
    DECLARE_CONST_UNICODE_STRING(uMbInt,       L"WlanMbInt");
    DECLARE_CONST_UNICODE_STRING(uMbMask,      L"WlanMbMask");
    DECLARE_CONST_UNICODE_STRING(uEventCnt,    L"WlanEventCount");
    DECLARE_CONST_UNICODE_STRING(uFailCmd,     L"WlanLastFailCmd");
    DECLARE_CONST_UNICODE_STRING(uFailErr,     L"WlanLastFailErr");
    DECLARE_CONST_UNICODE_STRING(uFailIovar,   L"WlanLastFailIovar");
    DECLARE_CONST_UNICODE_STRING(uConnStep,    L"WlanConnectStepMask");
    DECLARE_CONST_UNICODE_STRING(uJoinVer,     L"WlanConnectJoinVer");
    DECLARE_CONST_UNICODE_STRING(uJoinErr,     L"WlanConnectJoinErr");
    DECLARE_CONST_UNICODE_STRING(uJoinVerNeg,  L"WlanJoinVerNegotiated");
    DECLARE_CONST_UNICODE_STRING(uScanVerNeg,  L"WlanScanVerNegotiated");
    DECLARE_CONST_UNICODE_STRING(uJoinVerRaw,  L"WlanJoinVerRaw");
    DECLARE_CONST_UNICODE_STRING(uScanVerRaw,  L"WlanScanVerRaw");
    DECLARE_CONST_UNICODE_STRING(uEvtMsgsMode, L"WlanEventMsgsMode");
    DECLARE_CONST_UNICODE_STRING(uEvtMsgsErr,  L"WlanEventMsgsErr");
    DECLARE_CONST_UNICODE_STRING(uRxAdvCalls,  L"WlanRxAdvanceCalls");
    DECLARE_CONST_UNICODE_STRING(uRxReapAdv,   L"WlanRxReapedAdvance");
    DECLARE_CONST_UNICODE_STRING(uRxDropNoAs,  L"WlanRxDroppedNoAssoc");
    DECLARE_CONST_UNICODE_STRING(uRxDiagEat,   L"WlanRxEatenDiagPump");
    DECLARE_CONST_UNICODE_STRING(uRxEmitFail,  L"WlanRxEmitFail");
    DECLARE_CONST_UNICODE_STRING(uRxNoSpace,   L"WlanRxNoRingSpace");
    DECLARE_CONST_UNICODE_STRING(uRxBadPkt,    L"WlanRxBadPktId");
    DECLARE_CONST_UNICODE_STRING(uRxState,     L"WlanRxState");
    DECLARE_CONST_UNICODE_STRING(uLastAssocSt, L"WlanLastAssocStatus");
    DECLARE_CONST_UNICODE_STRING(uKeysInst,    L"WlanKeysInstalled");
    DECLARE_CONST_UNICODE_STRING(uFlowReady,   L"WlanFlowRingReady");
    DECLARE_CONST_UNICODE_STRING(uTxSub,       L"WlanTxSubmitted");
    DECLARE_CONST_UNICODE_STRING(uTxCmp,       L"WlanTxCompleted");
    DECLARE_CONST_UNICODE_STRING(uTxNative,    L"WlanTxNative80211");
    DECLARE_CONST_UNICODE_STRING(uTxDrop,      L"WlanTxDropped");
    DECLARE_CONST_UNICODE_STRING(uRxDeliv,     L"WlanRxDelivered");
    DECLARE_CONST_UNICODE_STRING(uRxNative,    L"WlanRxNative80211");
    DECLARE_CONST_UNICODE_STRING(uFrCreateOk,  L"WlanFlowRingCreateOk");
    DECLARE_CONST_UNICODE_STRING(uFrDeleteOk,  L"WlanFlowRingDeleteOk");
    DECLARE_CONST_UNICODE_STRING(uConnWsec,      L"WlanLastConnectWsec");
    DECLARE_CONST_UNICODE_STRING(uConnWpaAuth,   L"WlanLastConnectWpaAuth");
    DECLARE_CONST_UNICODE_STRING(uConnMfp,       L"WlanLastConnectMfp");
    DECLARE_CONST_UNICODE_STRING(uConnSsid,      L"WlanLastConnectSsid");
    DECLARE_CONST_UNICODE_STRING(uConnStepName,  L"WlanLastConnectStepName");
    DECLARE_CONST_UNICODE_STRING(uConnWpaIeLen,  L"WlanConnectWpaIeLen");
    DECLARE_CONST_UNICODE_STRING(uLastIoctlCmd,  L"WlanLastIoctlCmd");
    DECLARE_CONST_UNICODE_STRING(uLastIoctlIov,  L"WlanLastIoctlIovar");
    DECLARE_CONST_UNICODE_STRING(uFwTrapCnt,     L"WlanFwTrapCount");
    DECLARE_CONST_UNICODE_STRING(uFwRecovCnt,    L"WlanFwRecoveryCount");
    DECLARE_CONST_UNICODE_STRING(uFwTrapAddr,    L"WlanFwTrapAddr");
    DECLARE_CONST_UNICODE_STRING(uFwTrapFlags,   L"WlanFwTrapFlags");
    DECLARE_CONST_UNICODE_STRING(uFwQuirks,      L"WlanFwQuirkPatches");
    DECLARE_CONST_UNICODE_STRING(uEapolRxCnt,    L"WlanEapolRxCount");
    DECLARE_CONST_UNICODE_STRING(uEapolTxCnt,    L"WlanEapolTxCount");
    DECLARE_CONST_UNICODE_STRING(uEapolTxM4Cnt,  L"WlanEapolTxM4Count");
    DECLARE_CONST_UNICODE_STRING(uAddKeyWaitMs,  L"WlanAddKeyWaitMs");
    DECLARE_CONST_UNICODE_STRING(uEapolRxKey1,   L"WlanEapolRxFirstKeyInfo");
    DECLARE_CONST_UNICODE_STRING(uEapolTxKey1,   L"WlanEapolTxFirstKeyInfo");
    DECLARE_CONST_UNICODE_STRING(uEapolRxKeyL,   L"WlanEapolRxLastKeyInfo");
    DECLARE_CONST_UNICODE_STRING(uEapolTxKeyL,   L"WlanEapolTxLastKeyInfo");
    DECLARE_CONST_UNICODE_STRING(uEapolRxDrop,   L"WlanEapolRxDroppedPreAssoc");
    DECLARE_CONST_UNICODE_STRING(uEapolRxBuf,    L"WlanEapolRxBufferedPreAssoc");
    DECLARE_CONST_UNICODE_STRING(uSecSsid,       L"WlanLastSecConnectSsid");
    DECLARE_CONST_UNICODE_STRING(uSecWsec,       L"WlanLastSecWsec");
    DECLARE_CONST_UNICODE_STRING(uSecWpaAuth,    L"WlanLastSecWpaAuth");
    DECLARE_CONST_UNICODE_STRING(uSecMfp,        L"WlanLastSecMfp");
    DECLARE_CONST_UNICODE_STRING(uSecWpaIeLen,   L"WlanLastSecWpaIeLen");
    DECLARE_CONST_UNICODE_STRING(uSecReqIeLen,   L"WlanLastSecAssocReqIeLen");
    DECLARE_CONST_UNICODE_STRING(uSecRespIeLen,  L"WlanLastSecAssocRespIeLen");
    DECLARE_CONST_UNICODE_STRING(uSecTgtBssid,   L"WlanSecTargetBssid");
    DECLARE_CONST_UNICODE_STRING(uSecConnBssid,  L"WlanSecConnBssid");
    DECLARE_CONST_UNICODE_STRING(uSecBcnMeta,    L"WlanSecBcnMeta");
    DECLARE_CONST_UNICODE_STRING(uSecBcnRsnHex,  L"WlanSecBcnRsnHex");
    DECLARE_CONST_UNICODE_STRING(uSecReqRsnHex,  L"WlanSecReqRsnHex");
    DECLARE_CONST_UNICODE_STRING(uSecBcnTags,    L"WlanSecBcnTags");
    DECLARE_CONST_UNICODE_STRING(uSecBcnFullHex, L"WlanSecBcnFullHex");
    DECLARE_CONST_UNICODE_STRING(uSecAssocParms, L"WlanSecAssocParamsHex");
    DECLARE_CONST_UNICODE_STRING(uWsecKeyErr,    L"WlanWsecKeyLastErr");
    DECLARE_CONST_UNICODE_STRING(uWsecKeyOk,     L"WlanWsecKeyCountOk");
    DECLARE_CONST_UNICODE_STRING(uWsecKeyFail,   L"WlanWsecKeyCountFail");

    ULONG pciCmd = WlanBusCfgRead32(DevCtx, 0x04U);
    ULONG msiCap = WlanFindPciCapOffset(DevCtx, 0x05U);
    ULONG msiCtl = 0U, msiAddrLo = 0U, msiData = 0U;
    if (msiCap != 0U && msiCap <= 0xF0U) {
        msiCtl    = WlanBusCfgRead32(DevCtx, msiCap);
        msiAddrLo = WlanBusCfgRead32(DevCtx, msiCap + 0x04U);
        BOOLEAN is64 = (((msiCtl >> 16) & (1U << 7)) != 0U) ? TRUE : FALSE;
        msiData   = WlanBusCfgRead32(DevCtx, msiCap + (is64 ? 0x0CU : 0x08U)) & 0xFFFFU;
    }

    uint16_t h2dW = 0U, h2dR = 0U, d2hW = 0U, d2hR = 0U;
    ULONG ioctlSent = 0U, ioctlResp = 0U, eventCnt = 0U;
    ULONG lastIoctlErr = 0U, msgBufErr = 0U;
    ULONG failCmd = 0U, failErr = 0U;
    ULONG mbInt = 0U, mbMask = 0U;
    ULONG flags = 0U;
    ULONG connStepMask = 0U, joinVer = 0U, joinErr = 0U, keysInst = 0U, flowReady = 0U;
    ULONG joinVerNeg = 0U, scanVerNeg = 0U, joinVerRaw = 0U, scanVerRaw = 0U, lastAssocSt = 0U;
    ULONG txSub = 0U, txCmp = 0U, txNative = 0U, txDrop = 0U;
    ULONG rxDeliv = 0U, rxNative = 0U;
    ULONG frCreateOk = 0U, frDeleteOk = 0U;
    ULONG connWsec = 0U, connWpaAuth = 0U, connMfp = 0U, connWpaIeLen = 0U;
    ULONG lastIoctlCmd = 0U;
    ULONG fwTrapCnt = 0U, fwRecovCnt = 0U, fwTrapAddr = 0U, fwTrapFlags = 0U, fwQuirks = 0U;
    ULONG eapolRxCnt = 0U, eapolTxCnt = 0U;
    ULONG eapolRxKey1 = 0U, eapolTxKey1 = 0U, eapolRxKeyL = 0U, eapolTxKeyL = 0U;
    ULONG eapolRxDrop = 0U, eapolRxBuf = 0U;
    ULONG secWsec = 0U, secWpaAuth = 0U, secMfp = 0U, secWpaIeLen = 0U;
    ULONG secReqIeLen = 0U, secRespIeLen = 0U, secBcnMeta = 0U;
    ULONG wsecKeyErr = 0U, wsecKeyOk = 0U, wsecKeyFail = 0U;
    UCHAR secTgtBssid[6];
    UCHAR secConnBssid[6];
    char secBcnRsnHex[160];
    char secReqRsnHex[160];
    UCHAR connSsid[BRCM_MSGBUF_MAX_SSID_LEN + 1U];
    UINT8 connSsidLen = 0U;
    UCHAR secSsid[BRCM_MSGBUF_MAX_SSID_LEN + 1U];
    UINT8 secSsidLen = 0U;
    char failIovar[24];
    char lastIoctlIovar[24];
    char connStepName[24];
    RtlZeroMemory(secTgtBssid, sizeof(secTgtBssid));
    RtlZeroMemory(secConnBssid, sizeof(secConnBssid));
    RtlZeroMemory(secBcnRsnHex, sizeof(secBcnRsnHex));
    RtlZeroMemory(secReqRsnHex, sizeof(secReqRsnHex));
    RtlZeroMemory(connSsid, sizeof(connSsid));
    RtlZeroMemory(secSsid, sizeof(secSsid));
    RtlZeroMemory(failIovar, sizeof(failIovar));
    RtlZeroMemory(lastIoctlIovar, sizeof(lastIoctlIovar));
    RtlZeroMemory(connStepName, sizeof(connStepName));

    WdfSpinLockAcquire(DevCtx->HwLock);
    if (DevCtx->MsgBuf.initialized) {
        brcm_msgbuf_get_ctrl_indices(&DevCtx->MsgBuf, &h2dW, &h2dR, &d2hW, &d2hR);
        mbInt  = brcm_msgbuf_read_mb_int(&DevCtx->MsgBuf);
        mbMask = brcm_msgbuf_read_mb_mask(&DevCtx->MsgBuf);
        if (DevCtx->ActiveTxFlowId != 0U &&
            brcm_msgbuf_flowring_is_created(&DevCtx->MsgBuf, DevCtx->ActiveTxFlowId)) {
            flowReady = 1U;
        }
    }
    ioctlSent    = DevCtx->MsgBuf.ioctl_sent_count;
    ioctlResp    = DevCtx->MsgBuf.ioctl_resp_count;
    eventCnt     = DevCtx->MsgBuf.event_rx_count;
    frCreateOk   = DevCtx->MsgBuf.flowring_create_ok;
    frDeleteOk   = DevCtx->MsgBuf.flowring_delete_ok;
    lastIoctlCmd = DevCtx->MsgBuf.last_ioctl_cmd;
    RtlCopyMemory(lastIoctlIovar, DevCtx->MsgBuf.last_ioctl_iovar, sizeof(lastIoctlIovar));
    lastIoctlErr = (ULONG)DevCtx->MsgBuf.last_ioctl_status;
    failCmd      = DevCtx->MsgBuf.last_failed_ioctl_cmd;
    failErr      = (ULONG)DevCtx->MsgBuf.last_failed_ioctl_status;
    RtlCopyMemory(failIovar, DevCtx->MsgBuf.last_failed_iovar, sizeof(failIovar));
    msgBufErr    = (ULONG)DevCtx->MsgBuf.last_msgbuf_err;
    connStepMask = DevCtx->ConnectStepMask;
    joinVer      = DevCtx->ConnectJoinVer;
    joinErr      = (ULONG)DevCtx->ConnectJoinErr;
    joinVerNeg   = (ULONG)DevCtx->NegotiatedJoinVer;
    scanVerNeg   = (ULONG)DevCtx->NegotiatedScanVer;
    joinVerRaw   = DevCtx->JoinVerRaw;
    scanVerRaw   = DevCtx->ScanVerRaw;
    lastAssocSt  = (ULONG)DevCtx->AssocStatus;
    keysInst     = DevCtx->KeysInstalledCount;
    txSub        = DevCtx->TxSubmittedCount;
    txCmp        = DevCtx->TxCompletedCount;
    txNative     = DevCtx->TxNative80211Count;
    txDrop       = DevCtx->TxDroppedCount;
    rxDeliv      = DevCtx->RxDeliveredCount;
    rxNative     = DevCtx->RxNative80211Count;
    connWsec     = DevCtx->LastConnectWsec;
    connWpaAuth  = DevCtx->LastConnectWpaAuth;
    connMfp      = DevCtx->LastConnectMfp;
    connWpaIeLen = DevCtx->LastConnectWpaIeLen;
    RtlCopyMemory(connStepName, DevCtx->LastConnectStepName, sizeof(connStepName));
    fwTrapCnt    = DevCtx->FwTrapCount;
    fwRecovCnt   = DevCtx->FwRecoveryCount;
    fwTrapAddr   = DevCtx->LastTrapAddr;
    fwTrapFlags  = DevCtx->LastTrapFlags;
    fwQuirks     = DevCtx->FwQuirkPatches;
    eapolRxCnt   = DevCtx->EapolRxCount;
    eapolTxCnt   = DevCtx->EapolTxCount;
    eapolRxKey1  = DevCtx->EapolRxFirstKeyInfo;
    eapolTxKey1  = DevCtx->EapolTxFirstKeyInfo;
    eapolRxKeyL  = DevCtx->EapolRxLastKeyInfo;
    eapolTxKeyL  = DevCtx->EapolTxLastKeyInfo;
    eapolRxDrop  = DevCtx->EapolRxDroppedPreAssoc;
    eapolRxBuf   = DevCtx->EapolRxBufferedPreAssoc;
    secWsec      = DevCtx->LastSecWsec;
    secWpaAuth   = DevCtx->LastSecWpaAuth;
    secMfp       = DevCtx->LastSecMfp;
    secWpaIeLen  = DevCtx->LastSecWpaIeLen;
    secReqIeLen  = DevCtx->LastSecAssocReqIeLen;
    secRespIeLen = DevCtx->LastSecAssocRespIeLen;
    secBcnMeta   = DevCtx->LastSecBcnMeta;
    RtlCopyMemory(secTgtBssid, DevCtx->LastSecTargetBssid, sizeof(secTgtBssid));
    RtlCopyMemory(secConnBssid, DevCtx->LastSecConnBssid, sizeof(secConnBssid));
    RtlCopyMemory(secBcnRsnHex, DevCtx->LastSecBcnRsnHex, sizeof(secBcnRsnHex));
    RtlCopyMemory(secReqRsnHex, DevCtx->LastSecReqRsnHex, sizeof(secReqRsnHex));
    secBcnRsnHex[sizeof(secBcnRsnHex) - 1U] = '\0';
    secReqRsnHex[sizeof(secReqRsnHex) - 1U] = '\0';
    wsecKeyErr   = (ULONG)DevCtx->WsecKeyLastErr;
    wsecKeyOk    = DevCtx->WsecKeyCountOk;
    wsecKeyFail  = DevCtx->WsecKeyCountFail;
    connSsidLen  = (DevCtx->LastConnectSsidLen <= BRCM_MSGBUF_MAX_SSID_LEN)
                       ? DevCtx->LastConnectSsidLen
                       : (UINT8)BRCM_MSGBUF_MAX_SSID_LEN;
    if (connSsidLen > 0U) {
        RtlCopyMemory(connSsid, DevCtx->LastConnectSsid, connSsidLen);
    }
    secSsidLen   = (DevCtx->LastSecConnectSsidLen <= BRCM_MSGBUF_MAX_SSID_LEN)
                       ? DevCtx->LastSecConnectSsidLen
                       : (UINT8)BRCM_MSGBUF_MAX_SSID_LEN;
    if (secSsidLen > 0U) {
        RtlCopyMemory(secSsid, DevCtx->LastSecConnectSsid, secSsidLen);
    }
    flags        = (DevCtx->FwReady ? 0x01U : 0U) |
                   (DevCtx->MsgBuf.initialized ? 0x02U : 0U) |
                   (DevCtx->ClmUploaded ? 0x04U : 0U) |
                   (DevCtx->TxCapUploaded ? 0x08U : 0U) |
                   (DevCtx->RadioOn ? 0x10U : 0U) |
                   (DevCtx->AdapterStarted ? 0x20U : 0U) |
                   (DevCtx->MsgBuf.use_host_idx ? 0x40U : 0U) |
                   (DevCtx->BrcmDev.pcie2_is_64 ? 0x80U : 0U);
    WdfSpinLockRelease(DevCtx->HwLock);

    (void)WdfRegistryAssignULong(regKey, &uSharedVer,   (ULONG)DevCtx->SharedInfo.version);
    (void)WdfRegistryAssignULong(regKey, &uSharedFlags, DevCtx->SharedInfo.flags);
    (void)WdfRegistryAssignULong(regKey, &uRingInfo,    DevCtx->SharedInfo.ring_info_ptr);
    (void)WdfRegistryAssignULong(regKey, &uIoctlSent,   ioctlSent);
    (void)WdfRegistryAssignULong(regKey, &uIoctlResp,   ioctlResp);
    (void)WdfRegistryAssignULong(regKey, &uLastIoctl,   lastIoctlErr);
    (void)WdfRegistryAssignULong(regKey, &uDmaLo,       (ULONG)(DevCtx->RingPoolIova & 0xFFFFFFFFULL));
    (void)WdfRegistryAssignULong(regKey, &uDmaHi,       (ULONG)(DevCtx->RingPoolIova >> 32));
    (void)WdfRegistryAssignULong(regKey, &uPciCmd,      pciCmd);
    (void)WdfRegistryAssignULong(regKey, &uMsgBufErr,   msgBufErr);
    (void)WdfRegistryAssignULong(regKey, &uH2dCtrlIdx,  (((ULONG)h2dW) << 16) | (ULONG)h2dR);
    (void)WdfRegistryAssignULong(regKey, &uD2hCtrlIdx,  (((ULONG)d2hW) << 16) | (ULONG)d2hR);
    (void)WdfRegistryAssignULong(regKey, &uMsiCount,    (ULONG)InterlockedCompareExchange(&DevCtx->MsiCount, 0, 0));
    (void)WdfRegistryAssignULong(regKey, &uMsiCtl,      msiCtl);
    (void)WdfRegistryAssignULong(regKey, &uMsiAddrLo,   msiAddrLo);
    (void)WdfRegistryAssignULong(regKey, &uMsiData,     msiData);
    (void)WdfRegistryAssignULong(regKey, &uWdiCnt,      (ULONG)InterlockedCompareExchange(&DevCtx->WdiCmdCount, 0, 0));
    (void)WdfRegistryAssignULong(regKey, &uLastWdi,     (ULONG)DevCtx->LastWdiMsgId);
    (void)WdfRegistryAssignULong(regKey, &uFlags,       flags);
    (void)WdfRegistryAssignULong(regKey, &uMbInt,       mbInt);
    (void)WdfRegistryAssignULong(regKey, &uMbMask,      mbMask);
    (void)WdfRegistryAssignULong(regKey, &uEventCnt,    eventCnt);
    (void)WdfRegistryAssignULong(regKey, &uFailCmd,     failCmd);
    (void)WdfRegistryAssignULong(regKey, &uFailErr,     failErr);
    (void)WdfRegistryAssignULong(regKey, &uConnStep,    connStepMask);
    (void)WdfRegistryAssignULong(regKey, &uJoinVer,     joinVer);
    (void)WdfRegistryAssignULong(regKey, &uJoinErr,     joinErr);
    (void)WdfRegistryAssignULong(regKey, &uJoinVerNeg,  joinVerNeg);
    (void)WdfRegistryAssignULong(regKey, &uScanVerNeg,  scanVerNeg);
    (void)WdfRegistryAssignULong(regKey, &uJoinVerRaw,  joinVerRaw);
    (void)WdfRegistryAssignULong(regKey, &uScanVerRaw,  scanVerRaw);
    (void)WdfRegistryAssignULong(regKey, &uEvtMsgsMode,
                                 ((ULONG)DevCtx->EventMsgsNegotiated << 16) |
                                 ((ULONG)DevCtx->EventMsgsUseExt << 8) |
                                 (ULONG)DevCtx->EventMsgsLen);
    (void)WdfRegistryAssignULong(regKey, &uEvtMsgsErr, (ULONG)DevCtx->EventMsgsLastErr);
    (void)WdfRegistryAssignULong(regKey, &uRxAdvCalls, DevCtx->RxAdvanceCalls);
    (void)WdfRegistryAssignULong(regKey, &uRxReapAdv,  DevCtx->RxReapedAdvance);
    (void)WdfRegistryAssignULong(regKey, &uRxDropNoAs, DevCtx->RxDroppedNoAssoc);
    (void)WdfRegistryAssignULong(regKey, &uRxDiagEat,  DevCtx->RxEatenDiagPump);
    (void)WdfRegistryAssignULong(regKey, &uRxEmitFail, DevCtx->RxEmitFail);
    (void)WdfRegistryAssignULong(regKey, &uRxNoSpace,  DevCtx->RxNoRingSpace);
    (void)WdfRegistryAssignULong(regKey, &uRxBadPkt,   DevCtx->RxBadPktId);
    (void)WdfRegistryAssignULong(regKey, &uRxState,
                                 ((DevCtx->RxQueue != WDF_NO_HANDLE) ? 0x1UL : 0UL) |
                                 (DevCtx->RxQueueCancelled ? 0x10UL : 0UL) |
                                 (DevCtx->AssocIndicated ? 0x2UL : 0UL) |
                                 (DevCtx->Connected ? 0x4UL : 0UL) |
                                 (DevCtx->LinkUp ? 0x8UL : 0UL) |
                                 ((ULONG)DevCtx->EapolRxHold.count << 8));
    (void)WdfRegistryAssignULong(regKey, &uLastAssocSt, lastAssocSt);
    (void)WdfRegistryAssignULong(regKey, &uKeysInst,    keysInst);
    (void)WdfRegistryAssignULong(regKey, &uFlowReady,   flowReady);
    (void)WdfRegistryAssignULong(regKey, &uTxSub,       txSub);
    (void)WdfRegistryAssignULong(regKey, &uTxCmp,       txCmp);
    (void)WdfRegistryAssignULong(regKey, &uTxNative,    txNative);
    (void)WdfRegistryAssignULong(regKey, &uTxDrop,      txDrop);
    (void)WdfRegistryAssignULong(regKey, &uRxDeliv,     rxDeliv);
    (void)WdfRegistryAssignULong(regKey, &uRxNative,    rxNative);
    (void)WdfRegistryAssignULong(regKey, &uFrCreateOk,  frCreateOk);
    (void)WdfRegistryAssignULong(regKey, &uFrDeleteOk,  frDeleteOk);
    (void)WdfRegistryAssignULong(regKey, &uConnWsec,     connWsec);
    (void)WdfRegistryAssignULong(regKey, &uConnWpaAuth,  connWpaAuth);
    (void)WdfRegistryAssignULong(regKey, &uConnMfp,      connMfp);
    (void)WdfRegistryAssignULong(regKey, &uConnWpaIeLen, connWpaIeLen);
    (void)WdfRegistryAssignULong(regKey, &uLastIoctlCmd, lastIoctlCmd);
    (void)WdfRegistryAssignULong(regKey, &uFwTrapCnt,    fwTrapCnt);
    (void)WdfRegistryAssignULong(regKey, &uFwRecovCnt,   fwRecovCnt);
    (void)WdfRegistryAssignULong(regKey, &uFwTrapAddr,   fwTrapAddr);
    (void)WdfRegistryAssignULong(regKey, &uFwTrapFlags,  fwTrapFlags);
    (void)WdfRegistryAssignULong(regKey, &uFwQuirks,     fwQuirks);
    (void)WdfRegistryAssignULong(regKey, &uEapolRxCnt,   eapolRxCnt);
    (void)WdfRegistryAssignULong(regKey, &uEapolTxCnt,   eapolTxCnt);
    (void)WdfRegistryAssignULong(regKey, &uEapolTxM4Cnt, DevCtx->EapolTxM4Count);
    (void)WdfRegistryAssignULong(regKey, &uAddKeyWaitMs, DevCtx->AddKeyWaitMs);
    (void)WdfRegistryAssignULong(regKey, &uEapolRxKey1,  eapolRxKey1);
    (void)WdfRegistryAssignULong(regKey, &uEapolTxKey1,  eapolTxKey1);
    (void)WdfRegistryAssignULong(regKey, &uEapolRxKeyL,  eapolRxKeyL);
    (void)WdfRegistryAssignULong(regKey, &uEapolTxKeyL,  eapolTxKeyL);
    (void)WdfRegistryAssignULong(regKey, &uEapolRxDrop,  eapolRxDrop);
    (void)WdfRegistryAssignULong(regKey, &uEapolRxBuf,   eapolRxBuf);
    (void)WdfRegistryAssignULong(regKey, &uSecWsec,      secWsec);
    (void)WdfRegistryAssignULong(regKey, &uSecWpaAuth,   secWpaAuth);
    (void)WdfRegistryAssignULong(regKey, &uSecMfp,       secMfp);
    (void)WdfRegistryAssignULong(regKey, &uSecWpaIeLen,  secWpaIeLen);
    (void)WdfRegistryAssignULong(regKey, &uSecReqIeLen,  secReqIeLen);
    (void)WdfRegistryAssignULong(regKey, &uSecRespIeLen, secRespIeLen);
    (void)WdfRegistryAssignULong(regKey, &uSecBcnMeta,   secBcnMeta);
    (void)WdfRegistryAssignULong(regKey, &uWsecKeyErr,   wsecKeyErr);
    (void)WdfRegistryAssignULong(regKey, &uWsecKeyOk,    wsecKeyOk);
    (void)WdfRegistryAssignULong(regKey, &uWsecKeyFail,  wsecKeyFail);
    {
        char macAscii[18];
        WCHAR wideMac[18];
        WlanFormatMacAscii(secTgtBssid, macAscii);
        for (size_t mi = 0U; mi < 18U; mi++) {
            wideMac[mi] = (WCHAR)(UCHAR)macAscii[mi];
        }
        UNICODE_STRING uMacVal;
        uMacVal.Buffer        = wideMac;
        uMacVal.Length        = (USHORT)(17U * sizeof(WCHAR));
        uMacVal.MaximumLength = (USHORT)(18U * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uSecTgtBssid, &uMacVal);

        WlanFormatMacAscii(secConnBssid, macAscii);
        for (size_t mi = 0U; mi < 18U; mi++) {
            wideMac[mi] = (WCHAR)(UCHAR)macAscii[mi];
        }
        (void)WdfRegistryAssignUnicodeString(regKey, &uSecConnBssid, &uMacVal);
    }
    if (secBcnRsnHex[0] != '\0') {
        WCHAR wideHex[160];
        size_t hn = 0U;
        while (hn < 159U && secBcnRsnHex[hn] != '\0') {
            wideHex[hn] = (WCHAR)(UCHAR)secBcnRsnHex[hn];
            hn++;
        }
        wideHex[hn] = L'\0';
        UNICODE_STRING uHexVal;
        uHexVal.Buffer        = wideHex;
        uHexVal.Length        = (USHORT)(hn * sizeof(WCHAR));
        uHexVal.MaximumLength = (USHORT)((hn + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uSecBcnRsnHex, &uHexVal);
    }
    if (secReqRsnHex[0] != '\0') {
        WCHAR wideHex[160];
        size_t hn = 0U;
        while (hn < 159U && secReqRsnHex[hn] != '\0') {
            wideHex[hn] = (WCHAR)(UCHAR)secReqRsnHex[hn];
            hn++;
        }
        wideHex[hn] = L'\0';
        UNICODE_STRING uHexVal;
        uHexVal.Buffer        = wideHex;
        uHexVal.Length        = (USHORT)(hn * sizeof(WCHAR));
        uHexVal.MaximumLength = (USHORT)((hn + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uSecReqRsnHex, &uHexVal);
    }
    {
        /* Heap-allocated wide buffer for full Beacon IE dump (keeps kernel stack small) */
        PWCHAR wideBig = (PWCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                 768U * sizeof(WCHAR),
                                                 APPLE_WLAN_POOL_TAG);
        if (wideBig != NULL) {
            size_t n = 0U;
            WdfSpinLockAcquire(DevCtx->HwLock);
            while (n < 255U && DevCtx->LastSecBcnTags[n] != '\0') {
                wideBig[n] = (WCHAR)(UCHAR)DevCtx->LastSecBcnTags[n];
                n++;
            }
            WdfSpinLockRelease(DevCtx->HwLock);
            if (n > 0U) {
                wideBig[n] = L'\0';
                UNICODE_STRING uVal;
                uVal.Buffer        = wideBig;
                uVal.Length        = (USHORT)(n * sizeof(WCHAR));
                uVal.MaximumLength = (USHORT)((n + 1U) * sizeof(WCHAR));
                (void)WdfRegistryAssignUnicodeString(regKey, &uSecBcnTags, &uVal);
            }

            n = 0U;
            WdfSpinLockAcquire(DevCtx->HwLock);
            while (n < 767U && DevCtx->LastSecBcnFullHex[n] != '\0') {
                wideBig[n] = (WCHAR)(UCHAR)DevCtx->LastSecBcnFullHex[n];
                n++;
            }
            WdfSpinLockRelease(DevCtx->HwLock);
            if (n > 0U) {
                wideBig[n] = L'\0';
                UNICODE_STRING uVal;
                uVal.Buffer        = wideBig;
                uVal.Length        = (USHORT)(n * sizeof(WCHAR));
                uVal.MaximumLength = (USHORT)((n + 1U) * sizeof(WCHAR));
                (void)WdfRegistryAssignUnicodeString(regKey, &uSecBcnFullHex, &uVal);
            }

            n = 0U;
            WdfSpinLockAcquire(DevCtx->HwLock);
            while (n < 127U && DevCtx->LastSecAssocParamsHex[n] != '\0') {
                wideBig[n] = (WCHAR)(UCHAR)DevCtx->LastSecAssocParamsHex[n];
                n++;
            }
            WdfSpinLockRelease(DevCtx->HwLock);
            if (n > 0U) {
                wideBig[n] = L'\0';
                UNICODE_STRING uVal;
                uVal.Buffer        = wideBig;
                uVal.Length        = (USHORT)(n * sizeof(WCHAR));
                uVal.MaximumLength = (USHORT)((n + 1U) * sizeof(WCHAR));
                (void)WdfRegistryAssignUnicodeString(regKey, &uSecAssocParms, &uVal);
            }
            ExFreePoolWithTag(wideBig, APPLE_WLAN_POOL_TAG);
        }
    }
    if (secSsidLen > 0U) {
        WCHAR wideSecSsid[BRCM_MSGBUF_MAX_SSID_LEN + 1U];
        for (UINT8 si = 0U; si < secSsidLen; si++) {
            UCHAR ch = secSsid[si];
            wideSecSsid[si] = (ch >= 0x20U && ch <= 0x7EU) ? (WCHAR)ch : L'?';
        }
        wideSecSsid[secSsidLen] = L'\0';
        UNICODE_STRING uSecSsidVal;
        uSecSsidVal.Buffer        = wideSecSsid;
        uSecSsidVal.Length        = (USHORT)((SIZE_T)secSsidLen * sizeof(WCHAR));
        uSecSsidVal.MaximumLength = (USHORT)(((SIZE_T)secSsidLen + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uSecSsid, &uSecSsidVal);
    }
    if (connStepName[0] != '\0') {
        WCHAR wideStep[24];
        size_t sn = 0U;
        while (sn < 23U && connStepName[sn] != '\0') {
            wideStep[sn] = (WCHAR)(UCHAR)connStepName[sn];
            sn++;
        }
        wideStep[sn] = L'\0';
        UNICODE_STRING uStepVal;
        uStepVal.Buffer        = wideStep;
        uStepVal.Length        = (USHORT)(sn * sizeof(WCHAR));
        uStepVal.MaximumLength = (USHORT)((sn + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uConnStepName, &uStepVal);
    }
    if (lastIoctlIovar[0] != '\0') {
        WCHAR wideLastIov[24];
        size_t ln = 0U;
        while (ln < 23U && lastIoctlIovar[ln] != '\0') {
            wideLastIov[ln] = (WCHAR)(UCHAR)lastIoctlIovar[ln];
            ln++;
        }
        wideLastIov[ln] = L'\0';
        UNICODE_STRING uLastIovVal;
        uLastIovVal.Buffer        = wideLastIov;
        uLastIovVal.Length        = (USHORT)(ln * sizeof(WCHAR));
        uLastIovVal.MaximumLength = (USHORT)((ln + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uLastIoctlIov, &uLastIovVal);
    }
    if (connSsidLen > 0U) {
        WCHAR wideSsid[BRCM_MSGBUF_MAX_SSID_LEN + 1U];
        for (UINT8 si = 0U; si < connSsidLen; si++) {
            UCHAR ch = connSsid[si];
            wideSsid[si] = (ch >= 0x20U && ch <= 0x7EU) ? (WCHAR)ch : L'?';
        }
        wideSsid[connSsidLen] = L'\0';
        UNICODE_STRING uSsidVal;
        uSsidVal.Buffer        = wideSsid;
        uSsidVal.Length        = (USHORT)((SIZE_T)connSsidLen * sizeof(WCHAR));
        uSsidVal.MaximumLength = (USHORT)(((SIZE_T)connSsidLen + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uConnSsid, &uSsidVal);
    }
    if (failIovar[0] != '\0') {
        WCHAR wideIovar[24];
        size_t n = 0U;
        while (n < 23U && failIovar[n] != '\0') {
            wideIovar[n] = (WCHAR)(UCHAR)failIovar[n];
            n++;
        }
        wideIovar[n] = L'\0';
        UNICODE_STRING uIovarVal;
        uIovarVal.Buffer        = wideIovar;
        uIovarVal.Length        = (USHORT)(n * sizeof(WCHAR));
        uIovarVal.MaximumLength = (USHORT)((n + 1U) * sizeof(WCHAR));
        (void)WdfRegistryAssignUnicodeString(regKey, &uFailIovar, &uIovarVal);
    }

    apple_pcie_dart_info_t dartInfo;
    RtlZeroMemory(&dartInfo, sizeof(dartInfo));
    (void)apple_pcie_dart_query_info(&dartInfo);
    ULONGLONG dartErrAddr = (ULONGLONG)dartInfo.err_addr;
    ULONGLONG dartTcrTtbr = (ULONGLONG)dartInfo.tcr_ttbr;
    (void)WdfRegistryAssignULong(regKey, &uDartMode, (ULONG)dartInfo.mode);
    (void)WdfRegistryAssignULong(regKey, &uDartErr,  (ULONG)dartInfo.err_reg);
    (void)WdfRegistryAssignValue(regKey, &uDartErrAddr, REG_QWORD, sizeof(ULONGLONG), &dartErrAddr);
    (void)WdfRegistryAssignValue(regKey, &uDartTcrTtbr, REG_QWORD, sizeof(ULONGLONG), &dartTcrTtbr);

    if (DevCtx->MsgBuf.initialized && DevCtx->SharedInfo.console_addr != 0U) {
        char *asciiCon = (char *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                 APPLE_WLAN_FW_CONSOLE_BYTES,
                                                 APPLE_WLAN_POOL_TAG);
        WCHAR *wideCon = (WCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  APPLE_WLAN_FW_CONSOLE_BYTES * sizeof(WCHAR),
                                                  APPLE_WLAN_POOL_TAG);
        if (asciiCon != NULL && wideCon != NULL) {
            size_t n = brcm_msgbuf_read_console(&DevCtx->MsgBuf,
                                                asciiCon,
                                                APPLE_WLAN_FW_CONSOLE_BYTES);
            if (n >= APPLE_WLAN_FW_CONSOLE_BYTES) {
                n = APPLE_WLAN_FW_CONSOLE_BYTES - 1U;
            }
            for (size_t i = 0U; i < n; i++) {
                wideCon[i] = (WCHAR)(UCHAR)asciiCon[i];
            }
            wideCon[n] = L'\0';
            UNICODE_STRING uConVal;
            uConVal.Buffer        = wideCon;
            uConVal.Length        = (USHORT)(n * sizeof(WCHAR));
            uConVal.MaximumLength = (USHORT)((n + 1U) * sizeof(WCHAR));
            (void)WdfRegistryAssignUnicodeString(regKey, &uFwConsole, &uConVal);
        }
        if (wideCon != NULL) {
            ExFreePoolWithTag(wideCon, APPLE_WLAN_POOL_TAG);
        }
        if (asciiCon != NULL) {
            ExFreePoolWithTag(asciiCon, APPLE_WLAN_POOL_TAG);
        }
    }

    WdfRegistryClose(regKey);
}

static VOID WlanPublishDiagRegistry(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    WlanPublishDiagRegistryEx(DevCtx, FALSE);
}

/* Lock hierarchy helper: ALWAYS acquire HwLock (DISPATCH_LEVEL) outer,
 * WdfInterruptAcquireLock (DIRQL) inner so ISR & DPC/queue paths stay serialized. */
static VOID WlanSetFwReadySerialized(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN Ready,
    _In_ BOOLEAN SetRadioOn)
{
    if (DevCtx == NULL) {
        return;
    }
    if (DevCtx->HwLock != WDF_NO_HANDLE) {
        WdfSpinLockAcquire(DevCtx->HwLock);
    }
    if (DevCtx->Interrupt != WDF_NO_HANDLE) {
        WdfInterruptAcquireLock(DevCtx->Interrupt);
        DevCtx->FwReady = Ready;
        if (SetRadioOn) {
            DevCtx->RadioOn = TRUE;
        }
        WdfInterruptReleaseLock(DevCtx->Interrupt);
    } else {
        DevCtx->FwReady = Ready;
        if (SetRadioOn) {
            DevCtx->RadioOn = TRUE;
        }
    }
    if (DevCtx->HwLock != WDF_NO_HANDLE) {
        WdfSpinLockRelease(DevCtx->HwLock);
    }
}

static VOID WlanInvalidateBar0WindowsSerialized(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL) {
        return;
    }
    if (DevCtx->HwLock != WDF_NO_HANDLE) {
        WdfSpinLockAcquire(DevCtx->HwLock);
    }
    if (DevCtx->Interrupt != WDF_NO_HANDLE) {
        WdfInterruptAcquireLock(DevCtx->Interrupt);
        DevCtx->BrcmDev.cur_bar0_win = 0xFFFFFFFFU;
        DevCtx->BrcmDev.cur_wrap_win = 0xFFFFFFFFU;
        DevCtx->BrcmDev.bar2_synced  = false;
        WdfInterruptReleaseLock(DevCtx->Interrupt);
    } else {
        DevCtx->BrcmDev.cur_bar0_win = 0xFFFFFFFFU;
        DevCtx->BrcmDev.cur_wrap_win = 0xFFFFFFFFU;
        DevCtx->BrcmDev.bar2_synced  = false;
    }
    if (DevCtx->HwLock != WDF_NO_HANDLE) {
        WdfSpinLockRelease(DevCtx->HwLock);
    }
}

static VOID WlanAckAndRearmMsiSerialized(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL) {
        return;
    }
    if (DevCtx->HwLock != WDF_NO_HANDLE) {
        WdfSpinLockAcquire(DevCtx->HwLock);
    }
    if (DevCtx->Interrupt != WDF_NO_HANDLE) {
        (void)WdfInterruptSynchronize(DevCtx->Interrupt, AppleWlanEvtAckAndRearmMsiSync, DevCtx);
    } else if (DevCtx->FwReady && DevCtx->MsgBuf.initialized &&
               !DevCtx->DeviceQuiesced && !DevCtx->FwTrapDetected) {
        (void)brcm_msgbuf_ack_and_rearm_msi(&DevCtx->MsgBuf);
    }
    if (DevCtx->HwLock != WDF_NO_HANDLE) {
        WdfSpinLockRelease(DevCtx->HwLock);
    }
}

static VOID WlanHandleS0ixColdFallbackPassive(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN CanFlushWorkItem)
{
    if (DevCtx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    BOOLEAN wasConnected = FALSE;
    BOOLEAN wasRadioOn   = FALSE;
    UCHAR   oldBssid[6];
    UINT16  discPort     = 0U;
    RtlZeroMemory(oldBssid, sizeof(oldBssid));

    DevCtx->S0ixColdFallbacks++;
    DevCtx->S0ixRetained = FALSE;

    if (DevCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
        (void)WdfTimerStop(DevCtx->TaskWatchdogTimer, TRUE);
    }
    if (CanFlushWorkItem && DevCtx->WdiWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemFlush(DevCtx->WdiWorkItem);
    }

    WdfSpinLockAcquire(DevCtx->HwLock);
    wasConnected = DevCtx->Connected;
    wasRadioOn   = (DevCtx->RadioOn || DevCtx->RadioBroughtUp) ? TRUE : FALSE;
    RtlCopyMemory(oldBssid, DevCtx->ConnectedBssid, sizeof(oldBssid));
    discPort = (DevCtx->StationPortId != 0U)
                   ? DevCtx->StationPortId
                   : DevCtx->ActiveConnectPortId;
    DevCtx->Connected        = FALSE;
    DevCtx->LinkUp           = FALSE;
    DevCtx->AssocIndicated   = FALSE;
    DevCtx->ActiveTxFlowId   = 0U;
    DevCtx->DeletingTxFlowId = 0U;
    brcm_eapol_rx_queue_clear(&DevCtx->EapolRxHold);
    for (UINT32 s = 0U; s < APPLE_WLAN_TX_POOL_COUNT; s++) {
        if (DevCtx->TxSlotBusy[s]) {
            PAPPLE_WLAN_QUEUE_CONTEXT owner = DevCtx->TxSlotOwner[s];
            DevCtx->TxSlotOwner[s] = NULL;
            if (owner != NULL) {
                owner->ReadyToComplete++;
            }
        }
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    WlanSetFwReadySerialized(DevCtx, FALSE, FALSE);
    WlanInvalidateBar0WindowsSerialized(DevCtx);
    DevCtx->RadioBroughtUp = FALSE;
    (void)brcm_msgbuf_quiesce(&DevCtx->MsgBuf);

    WlanRemoveWifiPeerPassive(DevCtx);
    WlanSetAdapterMediaStatePassive(DevCtx, FALSE, 0ULL);

    if (wasConnected && WlanDiagHasNonZeroMac(oldBssid)) {
        uint8_t tlvBuf[64];
        size_t tlvLen = 0U;
        if (brcm_wdi_build_disassociation(oldBssid, 1U, true,
                                          tlvBuf, sizeof(tlvBuf), &tlvLen) == BRCM_OK) {
            WlanSendWdiIndication(DevCtx,
                                  WDI_INDICATION_DISASSOCIATION,
                                  discPort,
                                  0U,
                                  NDIS_STATUS_SUCCESS,
                                  tlvBuf,
                                  (SIZE_T)tlvLen);
        }
    }
    WlanNotifyAllTxQueues(DevCtx);

    WlanEnsurePciCommandEnabled(DevCtx);
    (void)brcm_pcie_sync_bar2_config(&DevCtx->BrcmDev);
    (void)WlanBringUpFirmwareAndRx(DevCtx);

    if (wasRadioOn && DevCtx->FwReady && DevCtx->MsgBuf.initialized && !DevCtx->DeviceQuiesced) {
        (void)WlanSyncSetRadioState(DevCtx, TRUE);
    }
    if (DevCtx->FwReady && DevCtx->MsgBuf.initialized && !DevCtx->DeviceQuiesced) {
        WlanAckAndRearmMsiSerialized(DevCtx);
    }
    WlanPublishDiagRegistryEx(DevCtx, TRUE);
}

static NTSTATUS BrcmStatusToNtStatus(brcm_status_t st)
{
    switch (st) {
    case BRCM_OK:              return STATUS_SUCCESS;
    case BRCM_ERR_INVALID_ARG: return STATUS_INVALID_PARAMETER;
    case BRCM_ERR_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case BRCM_ERR_BAD_FORMAT:  return STATUS_DATA_ERROR;
    case BRCM_ERR_NO_SPACE:    return STATUS_INSUFFICIENT_RESOURCES;
    case BRCM_ERR_TIMEOUT:     return STATUS_IO_TIMEOUT;
    case BRCM_ERR_NOT_READY:     return STATUS_DEVICE_NOT_READY;
    case BRCM_ERR_DMA_ALIGN:     return STATUS_DATATYPE_MISALIGNMENT;
    case BRCM_ERR_FW_MISSING:    return STATUS_OBJECT_NAME_NOT_FOUND;
    case BRCM_ERR_NVRAM_MISSING: return STATUS_OBJECT_NAME_NOT_FOUND;
    default:                     return STATUS_IO_DEVICE_ERROR;
    }
}

/* ==========================================================================
 * Firmware & NVRAM File Loader (DriverStore / SystemRoot\System32\drivers\brcm)
 * ========================================================================== */

static NTSTATUS WlanReadSystemFile(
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
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, byteLen, APPLE_WLAN_POOL_TAG);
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
        ExFreePoolWithTag(buf, APPLE_WLAN_POOL_TAG);
        return status;
    }

    *OutBuf = buf;
    *OutLen = iosb.Information;
    return STATUS_SUCCESS;
}

static VOID WlanFreeRegulatoryBlobs(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    DevCtx->FwDiag.clm_desc.data   = NULL;
    DevCtx->FwDiag.txcap_desc.data = NULL;
    DevCtx->ClmUploaded            = FALSE;
    DevCtx->TxCapUploaded          = FALSE;

    if (DevCtx->ClmBuf != NULL) {
        ExFreePoolWithTag(DevCtx->ClmBuf, APPLE_WLAN_POOL_TAG);
        DevCtx->ClmBuf = NULL;
        DevCtx->ClmLen = 0;
    }
    if (DevCtx->TxCapBuf != NULL) {
        ExFreePoolWithTag(DevCtx->TxCapBuf, APPLE_WLAN_POOL_TAG);
        DevCtx->TxCapBuf = NULL;
        DevCtx->TxCapLen = 0;
    }
}

static VOID WlanUploadRegulatoryBlobs(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (!DevCtx->MsgBuf.initialized) {
        return;
    }

    if (DevCtx->ClmBuf != NULL && DevCtx->ClmLen > 0U && DevCtx->FwDiag.has_clm) {
        DevCtx->FwDiag.clm_desc.data = DevCtx->ClmBuf;
        uint32_t chunks = 0U;
        brcm_status_t st = brcm_msgbuf_upload_blob(&DevCtx->MsgBuf,
                                                   0U,
                                                   &DevCtx->FwDiag.clm_desc,
                                                   BRCM_DLOAD_CHUNK_BYTES,
                                                   APPLE_WLAN_BLOB_CHUNK_POLL_LIMIT,
                                                   &chunks);
        DevCtx->ClmUploaded = (st == BRCM_OK) ? TRUE : FALSE;
        DbgPrintEx(DPFLTR_IHVNETWORK_ID,
                   (st == BRCM_OK) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: CLM upload (%Iu bytes, %u chunks) status=%d\n",
                   DevCtx->ClmLen, chunks, (int)st);
    }

    if (DevCtx->TxCapBuf != NULL && DevCtx->TxCapLen > 0U && DevCtx->FwDiag.has_txcap) {
        DevCtx->FwDiag.txcap_desc.data = DevCtx->TxCapBuf;
        uint32_t chunks = 0U;
        brcm_status_t st = brcm_msgbuf_upload_blob(&DevCtx->MsgBuf,
                                                   0U,
                                                   &DevCtx->FwDiag.txcap_desc,
                                                   BRCM_DLOAD_CHUNK_BYTES,
                                                   APPLE_WLAN_BLOB_CHUNK_POLL_LIMIT,
                                                   &chunks);
        DevCtx->TxCapUploaded = (st == BRCM_OK) ? TRUE : FALSE;
        DbgPrintEx(DPFLTR_IHVNETWORK_ID,
                   (st == BRCM_OK) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: TxCap upload (%Iu bytes, %u chunks) status=%d\n",
                   DevCtx->TxCapLen, chunks, (int)st);
    }
}

static NTSTATUS WlanReadFirstSystemFile(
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
        NTSTATUS st = WlanReadSystemFile(Paths[i], MaxBytes, OutBuf, OutLen);
        if (NT_SUCCESS(st)) {
            return STATUS_SUCCESS;
        }
        lastStatus = st;
    }
    return lastStatus;
}

typedef struct _WLAN_REL_FILE_PROBE_CTX {
    SIZE_T  MaxBytes;
    PUCHAR *OutBuf;
    SIZE_T *OutLen;
    NTSTATUS LastStatus;
} WLAN_REL_FILE_PROBE_CTX;

static VOID WlanQueryRegStringAsciiOptional(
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

static VOID WlanQueryBoardHints(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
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
        WlanQueryRegStringAsciiOptional(biosKey, L"SystemProductName",
                                        OutSmbiosProduct, ProdCap);
        WlanQueryRegStringAsciiOptional(biosKey, L"SystemSkuNumber",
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
            WlanQueryRegStringAsciiOptional(devKey, L"BoardCodename",
                                            OutRegCodename, CodenameCap);
            WlanQueryRegStringAsciiOptional(devKey, L"AcpiBoardHint",
                                            OutAcpiHint, AcpiCap);
            WdfRegistryClose(devKey);
        }

        WDFKEY svcKey = NULL;
        if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
                WdfDeviceGetDriver(DevCtx->WdfDevice),
                KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &svcKey)) &&
            svcKey != NULL) {
            if (OutRegCodename[0] == '\0') {
                WlanQueryRegStringAsciiOptional(svcKey, L"BoardCodename",
                                                OutRegCodename, CodenameCap);
            }
            if (OutAcpiHint[0] == '\0') {
                WlanQueryRegStringAsciiOptional(svcKey, L"AcpiBoardHint",
                                                OutAcpiHint, AcpiCap);
            }
            WdfRegistryClose(svcKey);
        }
    }
}

static bool WlanProbeDriverRelativeFile(const char *RelPath, void *Ctx)
{
    WLAN_REL_FILE_PROBE_CTX *pctx = (WLAN_REL_FILE_PROBE_CTX *)Ctx;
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

    NTSTATUS st = WlanReadSystemFile(ntPath, pctx->MaxBytes, pctx->OutBuf, pctx->OutLen);
    pctx->LastStatus = st;
    return NT_SUCCESS(st) ? true : false;
}

static NTSTATUS WlanBootChipFirmware(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    PUCHAR rawFw = NULL;
    SIZE_T rawFwLen = 0;
    PUCHAR rawSig = NULL;
    SIZE_T rawSigLen = 0;
    PUCHAR rawNvramTxt = NULL;
    SIZE_T rawNvramTxtLen = 0;
    PUCHAR rawClm = NULL;
    SIZE_T rawClmLen = 0;
    PUCHAR rawTxCap = NULL;
    SIZE_T rawTxCapLen = 0;
    PUCHAR nvramScratch = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    WlanFreeRegulatoryBlobs(DevCtx);

    static const PCWSTR kFw4387[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,maldives.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.trx",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,maldives.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.trx",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4387c2-pcie.trx",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\bcm4387-c2\\wifi\\C-4387__s-C2\\hokkaido.trx"
    };
    static const PCWSTR kNv4387[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.txt",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,maldives.txt",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.txt",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.txt",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,maldives.txt",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.txt",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4387c2-pcie.txt",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\bcm4387-c2\\wifi\\C-4387__s-C2\\P-hokkaido_M-TPHN_V-u__m-2.1.txt"
    };
    static const PCWSTR kClm4387[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.clm_blob",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,maldives.clm_blob",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.clm_blob",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.clmb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.clm_blob",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,maldives.clm_blob",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.clm_blob",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.clmb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4387c2-pcie.clmb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\bcm4387-c2\\wifi\\C-4387__s-C2\\hokkaido.clmb"
    };
    static const PCWSTR kTxCap4387[] = {
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.txcap_blob",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.apple,maldives.txcap_blob",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.txcap_blob",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4387c2-pcie.txcb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,hokkaido.txcap_blob",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.apple,maldives.txcap_blob",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.txcap_blob",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4387c2-pcie.txcb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4387c2-pcie.txcb",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\bcm4387-c2\\wifi\\C-4387__s-C2\\hokkaido.txcb"
    };

    static const PCWSTR kFw4378[] = {
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4378b1-pcie.trx",
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4378b1-pcie.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.bin",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.trx",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4378b1-pcie.trx"
    };
    static const PCWSTR kNv4378[] = {
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4378b1-pcie.txt",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.txt",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4378b1-pcie.txt"
    };
    static const PCWSTR kClm4378[] = {
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4378b1-pcie.clmb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.clmb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4378b1-pcie.clmb"
    };
    static const PCWSTR kTxCap4378[] = {
        L"\\SystemRoot\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\brcmfmac4378b1-pcie.txcb",
        L"\\SystemRoot\\System32\\drivers\\brcm\\brcmfmac4378b1-pcie.txcb",
        L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\brcmfmac4378b1-pcie.txcb"
    };

    NTSTATUS fwFileStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    NTSTATUS nvFileStatus = STATUS_OBJECT_NAME_NOT_FOUND;

    if (DevCtx->BrcmDev.chip_id == BRCM_CHIP_ID_4388) {
        char regCodename[64];
        char smbiosProduct[64];
        char smbiosSku[64];
        char acpiHint[64];
        char matchedPath[BRCM_FW_PATH_MAX_CHARS];
        WLAN_REL_FILE_PROBE_CTX probeCtx;

        WlanQueryBoardHints(DevCtx,
                            regCodename, sizeof(regCodename),
                            smbiosProduct, sizeof(smbiosProduct),
                            smbiosSku, sizeof(smbiosSku),
                            acpiHint, sizeof(acpiHint));

        probeCtx.MaxBytes   = APPLE_WLAN_MAX_FW_BYTES;
        probeCtx.OutBuf     = &rawFw;
        probeCtx.OutLen     = &rawFwLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
        if (brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_FW, regCodename,
                                        smbiosProduct, smbiosSku, acpiHint,
                                        WlanProbeDriverRelativeFile, &probeCtx,
                                        matchedPath, sizeof(matchedPath))) {
            fwFileStatus = STATUS_SUCCESS;
        } else {
            fwFileStatus = probeCtx.LastStatus;
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt: BCM4388 firmware missing (reg=%s, model=%s, sku=%s, status=0x%08X); adapter staying offline cleanly.\n",
                       regCodename[0] ? regCodename : "<none>",
                       smbiosProduct[0] ? smbiosProduct : "<none>",
                       smbiosSku[0] ? smbiosSku : "<none>",
                       fwFileStatus);
        }

        probeCtx.MaxBytes   = APPLE_WLAN_MAX_NVRAM_BYTES;
        probeCtx.OutBuf     = &rawNvramTxt;
        probeCtx.OutLen     = &rawNvramTxtLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
        if (brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_NVRAM, regCodename,
                                        smbiosProduct, smbiosSku, acpiHint,
                                        WlanProbeDriverRelativeFile, &probeCtx,
                                        matchedPath, sizeof(matchedPath))) {
            nvFileStatus = STATUS_SUCCESS;
        } else {
            nvFileStatus = probeCtx.LastStatus;
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt: BCM4388 NVRAM missing (reg=%s, model=%s, sku=%s, status=0x%08X); adapter staying offline cleanly.\n",
                       regCodename[0] ? regCodename : "<none>",
                       smbiosProduct[0] ? smbiosProduct : "<none>",
                       smbiosSku[0] ? smbiosSku : "<none>",
                       nvFileStatus);
        }

        probeCtx.MaxBytes   = APPLE_WLAN_MAX_SIG_BYTES;
        probeCtx.OutBuf     = &rawSig;
        probeCtx.OutLen     = &rawSigLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
        (void)brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_SIG, regCodename,
                                          smbiosProduct, smbiosSku, acpiHint,
                                          WlanProbeDriverRelativeFile, &probeCtx,
                                          matchedPath, sizeof(matchedPath));

        probeCtx.MaxBytes   = APPLE_WLAN_MAX_CLM_BYTES;
        probeCtx.OutBuf     = &rawClm;
        probeCtx.OutLen     = &rawClmLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
        (void)brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_CLM, regCodename,
                                          smbiosProduct, smbiosSku, acpiHint,
                                          WlanProbeDriverRelativeFile, &probeCtx,
                                          matchedPath, sizeof(matchedPath));

        probeCtx.MaxBytes   = APPLE_WLAN_MAX_CLM_BYTES;
        probeCtx.OutBuf     = &rawTxCap;
        probeCtx.OutLen     = &rawTxCapLen;
        probeCtx.LastStatus = STATUS_OBJECT_NAME_NOT_FOUND;
        (void)brcm_fw_find_4388_candidate(BRCM_FW_BLOB_WLAN_TXCAP, regCodename,
                                          smbiosProduct, smbiosSku, acpiHint,
                                          WlanProbeDriverRelativeFile, &probeCtx,
                                          matchedPath, sizeof(matchedPath));
    } else {
        const PCWSTR *fwPaths    = kFw4387;    ULONG fwCnt    = ARRAYSIZE(kFw4387);
        const PCWSTR *nvPaths    = kNv4387;    ULONG nvCnt    = ARRAYSIZE(kNv4387);
        const PCWSTR *clmPaths   = kClm4387;   ULONG clmCnt   = ARRAYSIZE(kClm4387);
        const PCWSTR *txcapPaths = kTxCap4387; ULONG txcapCnt = ARRAYSIZE(kTxCap4387);

        if (DevCtx->BrcmDev.chip_id == BRCM_CHIP_ID_4378) {
            fwPaths    = kFw4378;    fwCnt    = ARRAYSIZE(kFw4378);
            nvPaths    = kNv4378;    nvCnt    = ARRAYSIZE(kNv4378);
            clmPaths   = kClm4378;   clmCnt   = ARRAYSIZE(kClm4378);
            txcapPaths = kTxCap4378; txcapCnt = ARRAYSIZE(kTxCap4378);
        }

        /* Stage firmware (.trx / .bin) + NVRAM (.txt) + optional CLM (.clmb) / TxCap (.txcb) */
        fwFileStatus = WlanReadFirstSystemFile(fwPaths, fwCnt,
                                               APPLE_WLAN_MAX_FW_BYTES,
                                               &rawFw, &rawFwLen);
        if (!NT_SUCCESS(fwFileStatus)) {
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt: Firmware image missing (primary=%ws, status=0x%08X); adapter staying offline cleanly.\n",
                       fwPaths[0], fwFileStatus);
        }

        nvFileStatus = WlanReadFirstSystemFile(nvPaths, nvCnt,
                                               APPLE_WLAN_MAX_NVRAM_BYTES,
                                               &rawNvramTxt, &rawNvramTxtLen);
        if (!NT_SUCCESS(nvFileStatus)) {
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt: NVRAM calibration missing (primary=%ws, status=0x%08X); adapter staying offline cleanly.\n",
                       nvPaths[0], nvFileStatus);
        }

        /* Optional CLM (.clmb) & TxCap (.txcb) regulatory/calibration blobs */
        (void)WlanReadFirstSystemFile(clmPaths, clmCnt, APPLE_WLAN_MAX_CLM_BYTES,
                                      &rawClm, &rawClmLen);
        (void)WlanReadFirstSystemFile(txcapPaths, txcapCnt, APPLE_WLAN_MAX_CLM_BYTES,
                                      &rawTxCap, &rawTxCapLen);
    }

    nvramScratch = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                           APPLE_WLAN_MAX_NVRAM_BYTES,
                                           APPLE_WLAN_POOL_TAG);
    if (nvramScratch == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }

    brcm_fw_bundle_t bundle;
    brcm_memzero(&bundle, sizeof(bundle));
    bundle.fw_data           = rawFw;
    bundle.fw_len            = rawFwLen;
    bundle.nvram_txt         = (const char *)rawNvramTxt;
    bundle.nvram_txt_len     = rawNvramTxtLen;
    bundle.clm_data          = rawClm;
    bundle.clm_len           = rawClmLen;
    bundle.txcap_data        = rawTxCap;
    bundle.txcap_len         = rawTxCapLen;
    bundle.sig_data          = rawSig;
    bundle.sig_len           = rawSigLen;
    bundle.nvram_scratch     = nvramScratch;
    bundle.nvram_scratch_cap = APPLE_WLAN_MAX_NVRAM_BYTES;

    brcm_status_t bst = brcm_fw_stage_and_boot(&DevCtx->BrcmDev,
                                               &bundle,
                                               5000U,
                                               &DevCtx->SharedInfo,
                                               &DevCtx->FwDiag);
    status = BrcmStatusToNtStatus(bst);
    DevCtx->FwLoadStatus   = status;
    DevCtx->FwQuirkPatches = (bst == BRCM_OK) ? DevCtx->SharedInfo.quirk_patches : 0UL;
    DbgPrintEx(DPFLTR_IHVNETWORK_ID,
               (bst == BRCM_OK) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
               "AppleWlanBt: FW boot chip=0x%04X/%u cpu=%u fw=%IuB sig=%IuB nv=%IuB tcm=0x%X+0x%X bst=%d nt=0x%08X fwid=0x%08X shared=0x%08X quirks=0x%lX\n",
               DevCtx->BrcmDev.chip_id,
               DevCtx->BrcmDev.chip_rev,
               (unsigned)DevCtx->BrcmDev.cpu_type,
               rawFwLen,
               rawSigLen,
               rawNvramTxtLen,
               DevCtx->BrcmDev.tcm_base,
               DevCtx->BrcmDev.tcm_size,
               (int)bst,
               status,
               DevCtx->SharedInfo.fwid,
               DevCtx->SharedInfo.tcm_addr,
               DevCtx->FwQuirkPatches);

    /* Retain validated CLM & TxCap buffers so WlanUploadRegulatoryBlobs() can
     * stream them in 1024-byte chunks over MsgBuf clmload/txcapload IOVARs! */
    if (bst == BRCM_OK && DevCtx->FwDiag.has_clm && rawClm != NULL) {
        DevCtx->ClmBuf               = rawClm;
        DevCtx->ClmLen               = rawClmLen;
        DevCtx->FwDiag.clm_desc.data = DevCtx->ClmBuf;
        rawClm                       = NULL;
    } else {
        DevCtx->FwDiag.clm_desc.data = NULL;
    }
    if (bst == BRCM_OK && DevCtx->FwDiag.has_txcap && rawTxCap != NULL) {
        DevCtx->TxCapBuf               = rawTxCap;
        DevCtx->TxCapLen               = rawTxCapLen;
        DevCtx->FwDiag.txcap_desc.data = DevCtx->TxCapBuf;
        rawTxCap                       = NULL;
    } else {
        DevCtx->FwDiag.txcap_desc.data = NULL;
    }

Exit:
    if (nvramScratch != NULL) {
        ExFreePoolWithTag(nvramScratch, APPLE_WLAN_POOL_TAG);
    }
    if (rawTxCap != NULL) {
        ExFreePoolWithTag(rawTxCap, APPLE_WLAN_POOL_TAG);
    }
    if (rawClm != NULL) {
        ExFreePoolWithTag(rawClm, APPLE_WLAN_POOL_TAG);
    }
    if (rawNvramTxt != NULL) {
        ExFreePoolWithTag(rawNvramTxt, APPLE_WLAN_POOL_TAG);
    }
    if (rawSig != NULL) {
        ExFreePoolWithTag(rawSig, APPLE_WLAN_POOL_TAG);
    }
    if (rawFw != NULL) {
        ExFreePoolWithTag(rawFw, APPLE_WLAN_POOL_TAG);
    }
    return status;
}

/* ==========================================================================
 * DriverEntry & Unified PCIe WLAN / Bluetooth DeviceAdd Dispatch
 * ========================================================================== */

static BOOLEAN IsBluetoothHardwareId(_In_ PWDFDEVICE_INIT DeviceInit)
{
    /* Use WdfFdoInitAllocAndQueryProperty because PCI REG_MULTI_SZ HardwareIDs
     * exceed 256 bytes (e.g. PCI\VEN_14E4&DEV_5F71&SUBSYS_4387106B&REV_07 + 3
     * fallback IDs ~= 292 bytes) and would otherwise fail with STATUS_BUFFER_TOO_SMALL. */
    WDFMEMORY hwIdMem = WDF_NO_HANDLE;
    NTSTATUS status = WdfFdoInitAllocAndQueryProperty(DeviceInit,
                                                      DevicePropertyHardwareID,
                                                      NonPagedPoolNx,
                                                      WDF_NO_OBJECT_ATTRIBUTES,
                                                      &hwIdMem);
    if (!NT_SUCCESS(status) || hwIdMem == WDF_NO_HANDLE) {
        return FALSE;
    }

    SIZE_T bufBytes = 0;
    const WCHAR *hwIdBuf = (const WCHAR *)WdfMemoryGetBuffer(hwIdMem, &bufBytes);
    SIZE_T charCount = bufBytes / sizeof(WCHAR);
    BOOLEAN isBt = FALSE;

    if (hwIdBuf != NULL && charCount > 0U) {
        /* Scan every NUL-terminated string inside the REG_MULTI_SZ buffer */
        SIZE_T pos = 0U;
        while (pos < charCount && hwIdBuf[pos] != L'\0') {
            SIZE_T strStart = pos;
            while (pos < charCount && hwIdBuf[pos] != L'\0') {
                pos++;
            }
            SIZE_T strLen = pos - strStart;

            /* Match Broadcom PCIe BT IDs (DEV_5F69, DEV_5F71, DEV_5F72) */
            for (SIZE_T i = strStart; i + 6U <= strStart + strLen; i++) {
                if ((hwIdBuf[i] == L'D' || hwIdBuf[i] == L'd') &&
                    (hwIdBuf[i + 1U] == L'E' || hwIdBuf[i + 1U] == L'e') &&
                    (hwIdBuf[i + 2U] == L'V' || hwIdBuf[i + 2U] == L'v') &&
                    hwIdBuf[i + 3U] == L'_' &&
                    hwIdBuf[i + 4U] == L'5' &&
                    (hwIdBuf[i + 5U] == L'F' || hwIdBuf[i + 5U] == L'f')) {
                    isBt = TRUE;
                    break;
                }
            }
            /* Match ACPI BT fallback (*BT) */
            if (!isBt && strLen >= 2U) {
                WCHAR c0 = hwIdBuf[strStart + strLen - 2U];
                WCHAR c1 = hwIdBuf[strStart + strLen - 1U];
                if ((c0 == L'B' || c0 == L'b') && (c1 == L'T' || c1 == L't')) {
                    isBt = TRUE;
                }
            }
            if (isBt) {
                break;
            }
            if (pos < charCount) {
                pos++; /* advance past embedded NUL to next MULTI_SZ entry */
            }
        }
    }

    WdfObjectDelete(hwIdMem);
    return isBt;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AppleWlanBtEvtDriverDeviceAdd);
    config.EvtDriverUnload = AppleWlanBtEvtDriverUnload;
    config.DriverPoolTag   = APPLE_WLAN_POOL_TAG;

    WDFDRIVER driver = WDF_NO_HANDLE;
    NTSTATUS status = WdfDriverCreate(DriverObject,
                                      RegistryPath,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &config,
                                      &driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = AppleWlanDiagInit(driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Do NOT create \\Device\\AppleBtDiag here: standalone AppleBt.sys owns the
     * Bluetooth PCIe function (DEV_5F71) and \\Device\\AppleBtDiag. Only init BT diag
     * lazily if IsBluetoothHardwareId() actually routes a BT PDO into this driver. */
    g_WlanOwnsBtDiag = FALSE;

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleWlanBtEvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);

    AppleWlanDiagDriverUnload();
    if (g_WlanOwnsBtDiag) {
        AppleBtDiagDriverUnload();
        g_WlanOwnsBtDiag = FALSE;
    }
}

_Use_decl_annotations_
NTSTATUS AppleWlanBtEvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    if (IsBluetoothHardwareId(DeviceInit)) {
        if (!g_WlanOwnsBtDiag) {
            if (NT_SUCCESS(AppleBtDiagInit(Driver))) {
                g_WlanOwnsBtDiag = TRUE;
            }
        }
        if (g_WlanOwnsBtDiag) {
            (void)AppleBtDiagEnsureControlDevice(Driver);
        }
        return AppleBtInitDevice(DeviceInit);
    }

    (void)AppleWlanDiagEnsureControlDevice(Driver);
    return AppleWlanInitDevice(DeviceInit);
}

/* ==========================================================================
 * WLAN WiFiCx + NetAdapterCx Device Initialization
 * ========================================================================== */

NTSTATUS AppleWlanInitDevice(_Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;

    status = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WifiDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware       = AppleWlanEvtPrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware       = AppleWlanEvtReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry               = AppleWlanEvtD0Entry;
    pnpCallbacks.EvtDeviceD0Exit                = AppleWlanEvtD0Exit;
    pnpCallbacks.EvtDeviceSelfManagedIoInit     = AppleWlanEvtSelfManagedIoInit;
    pnpCallbacks.EvtDeviceSelfManagedIoCleanup  = AppleWlanEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);

    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, APPLE_WLAN_DEVICE_CONTEXT);

    WDFDEVICE device = WDF_NO_HANDLE;
    status = WdfDeviceCreate(&DeviceInit, &devAttrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfDeviceSetAlignmentRequirement(device, BRCM_DMA_GRANULE - 1U);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(device);
    RtlZeroMemory(devCtx, sizeof(*devCtx));
    devCtx->WdfDevice = device;

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfSpinLockCreate(&lockAttrs, &devCtx->HwLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    KeInitializeMutex(&devCtx->WorkDrainMutex, 0U);
    KeInitializeMutex(&devCtx->IoctlMutex, 0U);
    KeInitializeEvent(&devCtx->IoctlCompleteEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&devCtx->FlowRingEvent, NotificationEvent, FALSE);
    brcm_fw_trap_recovery_init(&devCtx->TrapRecovery);
    brcm_roam_default_policy(&devCtx->RoamPolicy);
    brcm_rx_repost_tracker_init(&devCtx->RxRepostTracker);
    devCtx->S0ixRetentionEnabled  = TRUE;
    devCtx->PowerSaveMode         = BRCM_PM_OFF;
    devCtx->DiagRegistryEnabled   = FALSE;
    devCtx->RxNotificationEnabled = TRUE;

    /* Dedicated PASSIVE_LEVEL WDI work item (serializes Connect / Keys / Scan / Assoc / Reset) */
    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleWlanEvtWdiWorkItem);
    wiCfg.AutomaticSerialization = FALSE;

    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &wiAttrs, &devCtx->WdiWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Passive-level WDI async task watchdog timer (< 3s deadlines; prevents 30s Event 5002 PLDR) */
    WDF_TIMER_CONFIG timerCfg;
    WDF_TIMER_CONFIG_INIT(&timerCfg, AppleWlanEvtTaskWatchdogTimer);
    timerCfg.AutomaticSerialization = FALSE;

    WDF_OBJECT_ATTRIBUTES timerAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject   = device;
    timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerCfg, &timerAttrs, &devCtx->TaskWatchdogTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Configure MSI interrupt object with DIRQL Enable/Disable mailbox re-arm hooks */
    WDF_INTERRUPT_CONFIG irqConfig;
    WDF_INTERRUPT_CONFIG_INIT(&irqConfig,
                              AppleWlanEvtInterruptIsr,
                              AppleWlanEvtInterruptDpc);
    irqConfig.EvtInterruptEnable  = AppleWlanEvtInterruptEnable;
    irqConfig.EvtInterruptDisable = AppleWlanEvtInterruptDisable;
    status = WdfInterruptCreate(device, &irqConfig, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->Interrupt);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Initialize WiFiCx device callbacks */
    WIFI_DEVICE_CONFIG wifiCfg;
    WIFI_DEVICE_CONFIG_INIT(&wifiCfg,
                            WDI_VERSION_LATEST,
                            AppleWlanEvtWificxSendCommand,
                            AppleWlanEvtWificxCreateAdapter,
                            AppleWlanEvtWificxCreateP2pDevice);

    status = WifiDeviceInitialize(device, &wifiCfg);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * 16 KiB DART-Aligned Common Buffer Helper & WiFiCx Capability Registration
 * ========================================================================== */

_Success_(NT_SUCCESS(return))
static NTSTATUS WlanAllocAlignedCommonBuf(
    _In_ WDFDMAENABLER DmaEnabler,
    _In_ SIZE_T RequestedBytes,
    _Out_ WDFCOMMONBUFFER *OutCommonBuf,
    _Outptr_ PUCHAR *OutVa,
    _Out_ UINT64 *OutIova)
{
    *OutCommonBuf = WDF_NO_HANDLE;
    *OutVa        = NULL;
    *OutIova      = 0ULL;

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
            brcm_dma_is_aligned((uint64_t)pa.QuadPart) &&
            ((((uint64_t)(uintptr_t)va) & 0xFFFULL) == 0ULL)) {
            *OutCommonBuf = cb;
            *OutVa        = va;
            *OutIova      = (UINT64)pa.QuadPart;
            return STATUS_SUCCESS;
        }
        WdfObjectDelete(cb);
        cb = WDF_NO_HANDLE;
    }

    /* Fallback: over-allocate by 16 KiB using default PAGE_SIZE alignment and manually
     * advance (VA, IOVA) to the next 16 KiB DART granule boundary. */
    status = WdfCommonBufferCreate(DmaEnabler,
                                   RequestedBytes + BRCM_DMA_GRANULE,
                                   WDF_NO_OBJECT_ATTRIBUTES,
                                   &cb);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PUCHAR rawVa = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(cb);
    PHYSICAL_ADDRESS rawPa = WdfCommonBufferGetAlignedLogicalAddress(cb);
    if (rawVa == NULL || rawPa.QuadPart == 0LL) {
        WdfObjectDelete(cb);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UINT64 rawIova    = (UINT64)rawPa.QuadPart;
    UINT64 alignDelta = (BRCM_DMA_GRANULE - (rawIova & (UINT64)BRCM_DMA_GRANULE_MASK)) &
                        (UINT64)BRCM_DMA_GRANULE_MASK;
    PUCHAR alignedVa  = rawVa + (SIZE_T)alignDelta;
    UINT64 alignedPa  = rawIova + alignDelta;

    if (!brcm_dma_is_aligned(alignedPa) ||
        ((((uint64_t)(uintptr_t)alignedVa) & 0xFFFULL) != 0ULL)) {
        WdfObjectDelete(cb);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    *OutCommonBuf = cb;
    *OutVa        = alignedVa;
    *OutIova      = alignedPa;
    return STATUS_SUCCESS;
}

static NTSTATUS WlanRegisterWificxCapabilities(
    _In_ WDFDEVICE Device,
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    NTSTATUS status;

    /* 1. General WiFiCx Device Capabilities */
    WIFI_DEVICE_CAPABILITIES devCaps;
    WIFI_DEVICE_CAPABILITIES_INIT(&devCaps);
    devCaps.HardwareRadioState          = TRUE;
    devCaps.SoftwareRadioState          = TRUE;
    devCaps.NumRxStreams                = 2U;
    devCaps.NumTxStreams                = 2U;
    devCaps.BluetoothCoexistenceSupport = WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;
    /* Keep SAE offload disabled on Apple Broadcom firmware (mgmt_tx returns BCME_UNSUPPORTED)
     * so Windows 11 nwifi.sys uses standard WPA2-PSK (RSNA_PSK + CCMP + 802.11w MFP/BIP)
     * without enforcing IEEE 802.11-2020 RSNXE strictness against WPA2 APs. */
    devCaps.ActionFramesSupported       = FALSE;
    devCaps.SAEAuthenticationSupported  = FALSE;
    status = WifiDeviceSetDeviceCapabilities(Device, &devCaps);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: WifiDeviceSetDeviceCapabilities failed (0x%08X)\n", status);
        return status;
    }

    /* 2. Station (STA) Capabilities (verified WPA/WPA2/MFP baseline matching M2 5a521bd) */
    static DOT11_AUTH_CIPHER_PAIR kUnicastPairs[] = {
        { DOT11_AUTH_ALGO_80211_OPEN,    DOT11_CIPHER_ALGO_NONE },
        { DOT11_AUTH_ALGO_WPA_PSK,       DOT11_CIPHER_ALGO_TKIP },
        { DOT11_AUTH_ALGO_WPA_PSK,       DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_RSNA_PSK,      DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_RSNA_PSK,      DOT11_CIPHER_ALGO_TKIP },
        { DOT11_AUTH_ALGO_RSNA,          DOT11_CIPHER_ALGO_CCMP },
        { DOT11_AUTH_ALGO_RSNA,          DOT11_CIPHER_ALGO_TKIP }
    };
    static DOT11_AUTH_CIPHER_PAIR kMcastMgmtPairs[] = {
        { DOT11_AUTH_ALGO_RSNA_PSK,      DOT11_CIPHER_ALGO_BIP },
        { DOT11_AUTH_ALGO_RSNA,          DOT11_CIPHER_ALGO_BIP }
    };

    WIFI_STATION_CAPABILITIES staCaps;
    WIFI_STATION_CAPABILITIES_INIT(&staCaps);
    staCaps.ScanSSIDListSize                    = 4U;
    staCaps.DesiredSSIDListSize                 = 1U;
    staCaps.PrivacyExemptionListSize            = 4U;
    staCaps.KeyMappingTableSize                 = 32U;
    staCaps.DefaultKeyTableSize                 = 6U;
    staCaps.WEPKeyValueMaxLength                = 13U;
    staCaps.MaxNumPerSTA                        = 1U;
    staCaps.MFPCapable                          = 1U;
    staCaps.NumSupportedUnicastAlgorithms       = ARRAYSIZE(kUnicastPairs);
    staCaps.UnicastAlgorithmsList               = kUnicastPairs;
    staCaps.NumSupportedMulticastDataAlgorithms = ARRAYSIZE(kUnicastPairs);
    staCaps.MulticastDataAlgorithmsList         = kUnicastPairs;
    staCaps.NumSupportedMulticastMgmtAlgorithms = ARRAYSIZE(kMcastMgmtPairs);
    staCaps.MulticastMgmtAlgorithmsList         = kMcastMgmtPairs;
    status = WifiDeviceSetStationCapabilities(Device, &staCaps);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: WifiDeviceSetStationCapabilities failed (0x%08X)\n", status);
        return status;
    }

    /* 3. PHY Capabilities (pool-allocated to keep ARM64 kernel stack small) */
    static const WDI_PHY_TYPE kPhyTypes[] = {
        WDI_PHY_TYPE_ERP,
        WDI_PHY_TYPE_OFDM,
        WDI_PHY_TYPE_HT,
        WDI_PHY_TYPE_VHT,
        WDI_PHY_TYPE_HE
    };
    static const UINT16 kBasicRates500Kbps[] = { 12U, 24U, 48U, 108U };
    const UINT8 rateFlag = (UINT8)(WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE);

    WIFI_PHY_INFO *phyList = (WIFI_PHY_INFO *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        ARRAYSIZE(kPhyTypes) * sizeof(WIFI_PHY_INFO),
        APPLE_WLAN_POOL_TAG);
    if (phyList == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (ULONG p = 0; p < ARRAYSIZE(kPhyTypes); p++) {
        phyList[p].PhyType               = kPhyTypes[p];
        phyList[p].NumberDataRateEntries = ARRAYSIZE(kBasicRates500Kbps);
        for (ULONG r = 0; r < ARRAYSIZE(kBasicRates500Kbps); r++) {
            phyList[p].DataRateList[r].DataRateFlag  = rateFlag;
            phyList[p].DataRateList[r].DataRateValue = kBasicRates500Kbps[r];
        }
    }

    WIFI_PHY_CAPABILITIES phyCaps;
    WIFI_PHY_CAPABILITIES_INIT(&phyCaps);
    phyCaps.NumPhyTypes = ARRAYSIZE(kPhyTypes);
    phyCaps.PhyInfoList = phyList;
    status = WifiDeviceSetPhyCapabilities(Device, &phyCaps);
    ExFreePoolWithTag(phyList, APPLE_WLAN_POOL_TAG);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: WifiDeviceSetPhyCapabilities failed (0x%08X)\n", status);
        return status;
    }

    /* 4. Band Capabilities (2.4 GHz + 5 GHz baseline matching M2 5a521bd; 6 GHz requires SAE) */
    static WDI_PHY_TYPE kBand2gPhys[] = {
        WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_HE
    };
    static WDI_PHY_TYPE kBand5gPhys[] = {
        WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE
    };
    static WDI_CHANNEL_MAPPING_ENTRY kBand2gChans[] = {
        {  1U, 2412U }, {  2U, 2417U }, {  3U, 2422U }, {  4U, 2427U },
        {  5U, 2432U }, {  6U, 2437U }, {  7U, 2442U }, {  8U, 2447U },
        {  9U, 2452U }, { 10U, 2457U }, { 11U, 2462U }, { 12U, 2467U },
        { 13U, 2472U }
    };
    static WDI_CHANNEL_MAPPING_ENTRY kBand5gChans[] = {
        {  36U, 5180U }, {  40U, 5200U }, {  44U, 5220U }, {  48U, 5240U },
        {  52U, 5260U }, {  56U, 5280U }, {  60U, 5300U }, {  64U, 5320U },
        { 100U, 5500U }, { 104U, 5520U }, { 108U, 5540U }, { 112U, 5560U },
        { 116U, 5580U }, { 120U, 5600U }, { 124U, 5620U }, { 128U, 5640U },
        { 132U, 5660U }, { 136U, 5680U }, { 140U, 5700U }, { 144U, 5720U },
        { 149U, 5745U }, { 153U, 5765U }, { 157U, 5785U }, { 161U, 5805U },
        { 165U, 5825U }
    };
    static UINT32 kBand2gWidths[] = { 20U, 40U };
    static UINT32 kBand5gWidths[] = { 20U, 40U, 80U, 160U };

    WIFI_BAND_INFO bandList[2];
    RtlZeroMemory(bandList, sizeof(bandList));

    bandList[0].BandID               = WDI_BAND_ID_2400;
    bandList[0].BandState            = TRUE;
    bandList[0].NumValidPhyTypes     = ARRAYSIZE(kBand2gPhys);
    bandList[0].ValidPhyTypeList     = kBand2gPhys;
    bandList[0].NumValidChannelTypes = ARRAYSIZE(kBand2gChans);
    bandList[0].ValidChannelTypes    = kBand2gChans;
    bandList[0].NumChannelWidths     = ARRAYSIZE(kBand2gWidths);
    bandList[0].ChannelWidthList     = kBand2gWidths;

    bandList[1].BandID               = WDI_BAND_ID_5000;
    bandList[1].BandState            = TRUE;
    bandList[1].NumValidPhyTypes     = ARRAYSIZE(kBand5gPhys);
    bandList[1].ValidPhyTypeList     = kBand5gPhys;
    bandList[1].NumValidChannelTypes = ARRAYSIZE(kBand5gChans);
    bandList[1].ValidChannelTypes    = kBand5gChans;
    bandList[1].NumChannelWidths     = ARRAYSIZE(kBand5gWidths);
    bandList[1].ChannelWidthList     = kBand5gWidths;

    WIFI_BAND_CAPABILITIES bandCaps;
    WIFI_BAND_CAPABILITIES_INIT(&bandCaps);
    bandCaps.NumBands     = ARRAYSIZE(bandList);
    bandCaps.BandInfoList = bandList;
    status = WifiDeviceSetBandCapabilities(Device, &bandCaps);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                   "AppleWlanBt: WifiDeviceSetBandCapabilities failed (0x%08X)\n", status);
        return status;
    }

    /* 5. Omit Wi-Fi Direct (P2P) capabilities until full LAA DeviceAddress /
     * InterfaceAddressList / algorithm lists are implemented so wificx.sys binds
     * the primary STA NETADAPTER directly into WlanSvc (matching MS wifihal.cpp). */
    UNREFERENCED_PARAMETER(DevCtx);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * PrepareHardware / ReleaseHardware: BAR0/BAR2 Mapping + 16 KiB DART DMA Pool
 * ========================================================================== */

_Use_decl_annotations_
NTSTATUS AppleWlanEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    NTSTATUS status;

    /* 1. Acquire PCI BUS_INTERFACE_STANDARD for BAR0 window config writes */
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

    ULONG vidDid = WlanBusCfgRead32(devCtx, 0x00U);
    if (vidDid == 0xFFFFFFFFU) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    devCtx->VendorId = (USHORT)(vidDid & 0xFFFFU);
    devCtx->DeviceId = (USHORT)((vidDid >> 16) & 0xFFFFU);

    /* Ensure PCI Memory Space & Bus Master are enabled (matches pci_enable_device + pci_set_master) */
    WlanEnsurePciCommandEnabled(devCtx);

    /* 2. Map BAR0 (registers: 64 KiB on BCM4387, 32 KiB on BCM4378) and BAR2 (16 MiB TCM) */
    ULONG memBarIndex = 0;
    devCtx->IsMessageSignaled = FALSE;
    ULONG resCount = WdfCmResourceListGetCount(ResourcesTranslated);
    for (ULONG i = 0; i < resCount; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc == NULL) {
            continue;
        }
        if (desc->Type == CmResourceTypeInterrupt) {
            if ((desc->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0U) {
                devCtx->IsMessageSignaled = TRUE;
            }
            continue;
        }
        if (desc->Type != CmResourceTypeMemory && desc->Type != CmResourceTypeMemoryLarge) {
            continue;
        }

        ULONGLONG rawStart64 = 0ULL;
        ULONGLONG rawLen64 = RtlCmDecodeMemIoResource(desc, &rawStart64);
        if (rawLen64 == 0ULL || rawLen64 > (ULONGLONG)MAXULONG) {
            continue;
        }
        PHYSICAL_ADDRESS startPa;
        startPa.QuadPart = (LONGLONG)rawStart64;
        ULONG barLen = (ULONG)rawLen64;

        /*
         * CRITICAL (Apple Silicon APCIE erratum / ARMv8 S1+S2 combination):
         * Apple Silicon PCIe BAR MMIO32 REQUIRES Device-nGnRE posted writes and raises
         * an asynchronous SError on Device-nGnRnE (PAGE_NOCACHE)! Stage-1 PAGE_WRITECOMBINE
         * combined with EL2 Stage-2 PTE_MEMATTR_DEVICE_nGnRE yields exact Device-nGnRE.
         */
        PUCHAR mapped = (PUCHAR)MmMapIoSpaceEx(startPa,
                                               barLen,
                                               PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (mapped == NULL) {
            mapped = (PUCHAR)MmMapIoSpaceEx(startPa,
                                            barLen,
                                            PAGE_READWRITE | PAGE_NOCACHE);
        }
        if (mapped == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (memBarIndex == 0) {
            devCtx->Bar0.PhysBase = startPa;
            devCtx->Bar0.Length   = barLen;
            devCtx->Bar0.VirtBase = mapped;
        } else if (memBarIndex == 1) {
            devCtx->Bar2.PhysBase = startPa;
            devCtx->Bar2.Length   = barLen;
            devCtx->Bar2.VirtBase = mapped;
        } else {
            MmUnmapIoSpace(mapped, barLen);
        }
        memBarIndex++;
    }

    if (devCtx->Bar0.VirtBase == NULL || devCtx->Bar2.VirtBase == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Safeguard against swapped BAR resource order: BAR0 is <= 1 MiB regs, BAR2 is >= 4 MiB TCM */
    if (devCtx->Bar0.Length >= 0x400000U && devCtx->Bar2.Length < 0x400000U) {
        APPLE_WLAN_BAR tmp = devCtx->Bar0;
        devCtx->Bar0 = devCtx->Bar2;
        devCtx->Bar2 = tmp;
    }

    /* 3. Bind freestanding bus ops and initialize SoC device state */
    devCtx->BusOps.bar0_read32      = WlanBusBar0Read32;
    devCtx->BusOps.bar0_write32     = WlanBusBar0Write32;
    devCtx->BusOps.bar2_read32      = WlanBusBar2Read32;
    devCtx->BusOps.bar2_write32     = WlanBusBar2Write32;
    devCtx->BusOps.bar2_read_block  = WlanBusBar2ReadBlock;
    devCtx->BusOps.bar2_write_block = WlanBusBar2WriteBlock;
    devCtx->BusOps.cfg_read32       = WlanBusCfgRead32;
    devCtx->BusOps.cfg_write32      = WlanBusCfgWrite32;
    devCtx->BusOps.barrier          = WlanBusBarrier;
    devCtx->BusOps.stall_us         = WlanBusStallUs;

    brcm_status_t bst = brcm_device_init(&devCtx->BrcmDev,
                                         devCtx->VendorId,
                                         devCtx->DeviceId,
                                         devCtx->Bar0.Length,
                                         devCtx->Bar2.Length,
                                         &devCtx->BusOps,
                                         devCtx);
    if (bst != BRCM_OK) {
        return BrcmStatusToNtStatus(bst);
    }

    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
               "AppleWlanBt: WLAN %04X:%04X chip=0x%04X/%u cpu=%u erom=%u arm=0x%X/0x%X pcie2=0x%X(rev%u) d11=%u tcm=0x%X+0x%X BAR0=0x%llX(0x%X) BAR2=0x%llX(0x%X)\n",
               devCtx->VendorId, devCtx->DeviceId,
               devCtx->BrcmDev.chip_id, devCtx->BrcmDev.chip_rev,
               (unsigned)devCtx->BrcmDev.cpu_type,
               devCtx->BrcmDev.erom_probed ? 1U : 0U,
               devCtx->BrcmDev.arm_core_base, devCtx->BrcmDev.arm_wrap_base,
               devCtx->BrcmDev.pcie2_core_base, (unsigned)devCtx->BrcmDev.pcie2_rev,
               devCtx->BrcmDev.d11_core_count,
               devCtx->BrcmDev.tcm_base, devCtx->BrcmDev.tcm_size,
               (unsigned long long)devCtx->Bar0.PhysBase.QuadPart, devCtx->Bar0.Length,
               (unsigned long long)devCtx->Bar2.PhysBase.QuadPart, devCtx->Bar2.Length);

    /* 4. Allocate 64-bit Scatter-Gather DMA Enabler & 16 KiB DART-aligned common buffers
     *    (supports 36-bit M2 16 GiB RAM 0x810000000..0xbde568000 and >32 GiB / >1 TB). */
    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfileScatterGather64Duplex, APPLE_WLAN_DMA_POOL_BYTES);
    status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfileScatterGather64, APPLE_WLAN_DMA_POOL_BYTES);
        status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    SIZE_T ringPoolBytes = APPLE_WLAN_DMA_POOL_BYTES;
    status = WlanAllocAlignedCommonBuf(devCtx->DmaEnabler,
                                       ringPoolBytes,
                                       &devCtx->RingCommonBuf,
                                       &devCtx->RingPoolVa,
                                       &devCtx->RingPoolPa);
    if (!NT_SUCCESS(status)) {
        ringPoolBytes = APPLE_WLAN_DMA_POOL_FALLBACK;
        status = WlanAllocAlignedCommonBuf(devCtx->DmaEnabler,
                                           ringPoolBytes,
                                           &devCtx->RingCommonBuf,
                                           &devCtx->RingPoolVa,
                                           &devCtx->RingPoolPa);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    devCtx->RingPoolBytes = ringPoolBytes;

    /* Map MsgBuf ring/control DMA pool into 32-bit PCIe DART IOVA via EL2 m1n1 HVC
     * (required on Apple M2 dart-apcie0 where BYPASS_SUPPORT=0 and VA=32-bit). */
    {
        bool mapped = false;
        devCtx->RingPoolIova = apple_pcie_dart_map(devCtx->RingPoolPa,
                                                   devCtx->RingPoolBytes,
                                                   &mapped);
        devCtx->RingPoolDartMapped = mapped ? TRUE : FALSE;
    }

    bst = brcm_dma_pool_init(&devCtx->DmaPool,
                             devCtx->RingPoolVa,
                             devCtx->RingPoolIova,
                             devCtx->RingPoolBytes);
    if (bst != BRCM_OK) {
        return BrcmStatusToNtStatus(bst);
    }

    /* Allocate DART-aligned, DART-mapped RX packet pool */
    SIZE_T rxSlabBytes = brcm_dma_align_up_size(APPLE_WLAN_RX_POOL_COUNT * APPLE_WLAN_RX_BUF_BYTES);
    status = WlanAllocAlignedCommonBuf(devCtx->DmaEnabler,
                                       rxSlabBytes,
                                       &devCtx->RxCommonBuf,
                                       &devCtx->RxSlabVa,
                                       &devCtx->RxSlabPa);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    devCtx->RxSlabBytes = rxSlabBytes;
    {
        bool mapped = false;
        devCtx->RxSlabIova = apple_pcie_dart_map(devCtx->RxSlabPa,
                                                 devCtx->RxSlabBytes,
                                                 &mapped);
        devCtx->RxSlabDartMapped = mapped ? TRUE : FALSE;
    }

    /* Allocate DART-aligned, DART-mapped TX bounce slab so NetAdapterCx TX fragments
     * (whose OS physical addresses are > 4 GiB on M2 16 GiB RAM) never fault 32-bit DART.
     * Fail PrepareHardware if allocation fails so TX can never silently wedge/drop all frames. */
    SIZE_T txSlabBytes = brcm_dma_align_up_size(APPLE_WLAN_TX_POOL_COUNT * APPLE_WLAN_TX_BUF_BYTES);
    status = WlanAllocAlignedCommonBuf(devCtx->DmaEnabler,
                                       txSlabBytes,
                                       &devCtx->TxCommonBuf,
                                       &devCtx->TxSlabVa,
                                       &devCtx->TxSlabPa);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                   "AppleWlanBt: TxCommonBuf allocation (%Iu bytes) failed: 0x%08X\n",
                   txSlabBytes, status);
        return status;
    }
    devCtx->TxSlabBytes = txSlabBytes;
    {
        bool mapped = false;
        devCtx->TxSlabIova = apple_pcie_dart_map(devCtx->TxSlabPa,
                                                 devCtx->TxSlabBytes,
                                                 &mapped);
        devCtx->TxSlabDartMapped = mapped ? TRUE : FALSE;
    }
    RtlZeroMemory(devCtx->TxSlotBusy, sizeof(devCtx->TxSlotBusy));
    RtlZeroMemory(devCtx->TxSlotOwner, sizeof(devCtx->TxSlotOwner));
    devCtx->TxSlotCursor = 0U;

    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
               "AppleWlanBt: DMA DART ring=0x%llX->0x%llX(%IuB,m=%u) rx=0x%llX->0x%llX(%IuB,m=%u) tx=0x%llX->0x%llX(%IuB,m=%u)\n",
               (unsigned long long)devCtx->RingPoolPa, (unsigned long long)devCtx->RingPoolIova,
               devCtx->RingPoolBytes, devCtx->RingPoolDartMapped ? 1U : 0U,
               (unsigned long long)devCtx->RxSlabPa, (unsigned long long)devCtx->RxSlabIova,
               devCtx->RxSlabBytes, devCtx->RxSlabDartMapped ? 1U : 0U,
               (unsigned long long)devCtx->TxSlabPa, (unsigned long long)devCtx->TxSlabIova,
               devCtx->TxSlabBytes, devCtx->TxSlabDartMapped ? 1U : 0U);

    /* 5. Upload firmware + NVRAM into BAR2 TCM and initialize MsgBuf rings */
    devCtx->DeviceQuiesced = FALSE;
    InterlockedExchange(&devCtx->DiagStopping, 0);
    status = WlanBootChipFirmware(devCtx);
    if (NT_SUCCESS(status)) {
        brcm_msgbuf_config_t mbCfg;
        brcm_msgbuf_default_config(&mbCfg);
        bst = brcm_msgbuf_init(&devCtx->MsgBuf,
                               &devCtx->BrcmDev,
                               &devCtx->SharedInfo,
                               &devCtx->DmaPool,
                               &mbCfg);
        if (bst != BRCM_OK) {
            devCtx->FwLoadStatus = BrcmStatusToNtStatus(bst);
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL,
                       "AppleWlanBt: brcm_msgbuf_init failed (bst=%d, nt=0x%08X); staying offline for diagnostics.\n",
                       (int)bst, devCtx->FwLoadStatus);
        } else {
            /* Upload CLM (.clmb) & TxCap (.txcb) blobs in 1024-byte chunks to unlock 5 GHz & 6 GHz */
            WlanUploadRegulatoryBlobs(devCtx);

            /* Strictly serialized 1-IOCTL-at-a-time post-init firmware configuration */
            WlanConfigureFirmwareAfterInit(devCtx);

            /* Pre-post RX buffers clamped to firmware shared.max_rxbufpost (Linux BRCMF_DEF_MAX_RXBUFPOST=255) */
            brcm_rx_repost_tracker_init(&devCtx->RxRepostTracker);
            UINT32 rxPostMax = (devCtx->SharedInfo.max_rxbufpost != 0U)
                                   ? (UINT32)devCtx->SharedInfo.max_rxbufpost
                                   : 255U;
            if (rxPostMax > APPLE_WLAN_RX_POOL_COUNT) {
                rxPostMax = APPLE_WLAN_RX_POOL_COUNT;
            }
            UINT32 posted = 0U;
            for (UINT32 idx = 0; idx < rxPostMax; idx++) {
                UINT64 bufIova = devCtx->RxSlabIova + ((UINT64)idx * APPLE_WLAN_RX_BUF_BYTES);
                if (brcm_msgbuf_post_rx_buf_batch(&devCtx->MsgBuf,
                                                  idx + 1U,
                                                  bufIova,
                                                  APPLE_WLAN_RX_BUF_BYTES) == BRCM_OK) {
                    posted++;
                } else {
                    brcm_rx_repost_tracker_mark(&devCtx->RxRepostTracker, idx);
                }
            }
            if (posted > 0U) {
                (void)brcm_msgbuf_commit_rx_post(&devCtx->MsgBuf, true);
            }
            WlanSetFwReadySerialized(devCtx, TRUE, TRUE);
            devCtx->RadioBroughtUp = FALSE;
            WlanDiagQueryMacIfNeeded(devCtx);
            /* Clear any stale MAILBOXINT raised during pre-connect polled startup IOCTLs
             * so EvtInterruptEnable gets a clean 0 -> non-zero MSI edge after IoConnectInterruptEx. */
            WlanAckAndRearmMsiSerialized(devCtx);
        }
    }

    devCtx->DeviceQuiesced = FALSE;
    InterlockedExchange(&devCtx->DiagStopping, 0);
    WlanPublishDiagRegistryEx(devCtx, TRUE);

    /* 6. Register mandatory WiFiCx device/station/PHY/band capabilities */
    status = WlanRegisterWificxCapabilities(Device, devCtx);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (g_WlanDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        g_ActiveWlanDevCtx = devCtx;
        WdfWaitLockRelease(g_WlanDiagLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS WlanBringUpFirmwareAndRx(_In_ PAPPLE_WLAN_DEVICE_CONTEXT devCtx)
{
    /* Reset DMA pool bump allocator cleanly before re-initializing MsgBuf rings */
    if (devCtx->RingPoolVa != NULL && devCtx->RingPoolIova != 0ULL && devCtx->RingPoolBytes >= BRCM_DMA_GRANULE) {
        brcm_status_t poolSt = brcm_dma_pool_init(&devCtx->DmaPool,
                                                  devCtx->RingPoolVa,
                                                  devCtx->RingPoolIova,
                                                  devCtx->RingPoolBytes);
        if (poolSt != BRCM_OK) {
            return BrcmStatusToNtStatus(poolSt);
        }
    }

    NTSTATUS status = WlanBootChipFirmware(devCtx);
    if (!NT_SUCCESS(status)) {
        /* Graceful offline degradation if firmware blobs are not yet provisioned */
        return STATUS_SUCCESS;
    }

    brcm_msgbuf_config_t mbCfg;
    brcm_msgbuf_default_config(&mbCfg);
    brcm_status_t bst = brcm_msgbuf_init(&devCtx->MsgBuf,
                                         &devCtx->BrcmDev,
                                         &devCtx->SharedInfo,
                                         &devCtx->DmaPool,
                                         &mbCfg);
    if (bst != BRCM_OK) {
        return BrcmStatusToNtStatus(bst);
    }

    /* Upload CLM (.clmb) & TxCap (.txcb) blobs in 1024-byte chunks to unlock 5 GHz & 6 GHz */
    WlanUploadRegulatoryBlobs(devCtx);

    /* Strictly serialized 1-IOCTL-at-a-time post-init firmware configuration */
    WlanConfigureFirmwareAfterInit(devCtx);

    /* Pre-post RX buffers clamped to firmware shared.max_rxbufpost */
    RtlZeroMemory(devCtx->TxSlotBusy, sizeof(devCtx->TxSlotBusy));
    RtlZeroMemory(devCtx->TxSlotOwner, sizeof(devCtx->TxSlotOwner));
    devCtx->TxSlotCursor     = 0U;
    devCtx->ActiveTxFlowId   = 0U;
    devCtx->DeletingTxFlowId = 0U;
    devCtx->AssocIndicated   = FALSE;
    devCtx->HaveAssocInfo    = FALSE;
    devCtx->AssocReqIesLen   = 0U;
    devCtx->AssocRespIesLen  = 0U;
    brcm_eapol_rx_queue_init(&devCtx->EapolRxHold);
    brcm_rx_repost_tracker_init(&devCtx->RxRepostTracker);
    UINT32 rxPostMax = (devCtx->SharedInfo.max_rxbufpost != 0U)
                           ? (UINT32)devCtx->SharedInfo.max_rxbufpost
                           : 255U;
    if (rxPostMax > APPLE_WLAN_RX_POOL_COUNT) {
        rxPostMax = APPLE_WLAN_RX_POOL_COUNT;
    }
    UINT32 posted = 0U;
    for (UINT32 idx = 0; idx < rxPostMax; idx++) {
        UINT64 bufIova = devCtx->RxSlabIova + ((UINT64)idx * APPLE_WLAN_RX_BUF_BYTES);
        if (brcm_msgbuf_post_rx_buf_batch(&devCtx->MsgBuf,
                                          idx + 1U,
                                          bufIova,
                                          APPLE_WLAN_RX_BUF_BYTES) == BRCM_OK) {
            posted++;
        } else {
            brcm_rx_repost_tracker_mark(&devCtx->RxRepostTracker, idx);
        }
    }
    if (posted > 0U) {
        (void)brcm_msgbuf_commit_rx_post(&devCtx->MsgBuf, true);
    }

    WlanSetFwReadySerialized(devCtx, TRUE, TRUE);
    devCtx->RadioBroughtUp = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtSelfManagedIoInit(WDFDEVICE Device)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    if (!devCtx->SelfManagedIoStarted) {
        devCtx->SelfManagedIoStarted = TRUE;
        AppleWlanBtOnPnpDeviceStarted();
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleWlanEvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    if (devCtx->SelfManagedIoStarted) {
        devCtx->SelfManagedIoStarted = FALSE;
        AppleWlanBtOnPnpDeviceStopped();
    }
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    devCtx->DeviceQuiesced = FALSE;
    InterlockedExchange(&devCtx->DiagStopping, 0);
    if (PreviousState != WdfPowerDeviceD3Final && devCtx->BrcmDev.initialized) {
        /* pci.sys already transitioned the function to D0; ensure MEM_SPACE|BUS_MASTER
         * and invalidate cached BAR0 windows / BAR2 sync state so 0x80 & 0x4E0 resync. */
        WlanEnsurePciCommandEnabled(devCtx);
        WlanInvalidateBar0WindowsSerialized(devCtx);
        (void)brcm_pcie_sync_bar2_config(&devCtx->BrcmDev);

        if (devCtx->S0ixRetained) {
            /* S0ix warm-resume probe: retain live firmware & FlowRings if PCIe link stayed up,
             * or gracefully fall back to a full cold reload + disconnect if link dropped. */
            if (brcm_msgbuf_check_s0ix_alive(&devCtx->MsgBuf)) {
                int16_t fwSt = 0;
                WlanSetFwReadySerialized(devCtx, TRUE, FALSE);
                devCtx->S0ixRetained = FALSE;
                devCtx->S0ixWarmResumes++;
                WlanAckAndRearmMsiSerialized(devCtx);
                (void)WlanSyncIovarSetU32(devCtx, "wowl_clear", 1U,
                                          APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
                (void)WlanSyncIovarSetU32(devCtx, "wowl", 0U,
                                          APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
                WlanApplyPowerSaveModeSync(devCtx, devCtx->PowerSaveMode);

                BOOLEAN restartTimer = FALSE;
                NETPACKETQUEUE rxQ = WDF_NO_HANDLE;
                WdfSpinLockAcquire(devCtx->HwLock);
                restartTimer = (devCtx->Connected || devCtx->LinkUp ||
                                devCtx->ScanTaskPending || devCtx->ConnectTaskPending)
                                   ? TRUE
                                   : FALSE;
                if (!devCtx->RxQueueCancelled) {
                    rxQ = devCtx->RxQueue;
                }
                WdfSpinLockRelease(devCtx->HwLock);

                if (restartTimer && devCtx->TaskWatchdogTimer != WDF_NO_HANDLE &&
                    !devCtx->DeviceQuiesced) {
                    ULONG pollMs = (InterlockedCompareExchange(&devCtx->MsiCount, 0, 0) > 0)
                                       ? APPLE_WLAN_DATAPATH_STALL_POLL_MS
                                       : APPLE_WLAN_DATAPATH_POLL_MS;
                    (void)WdfTimerStart(devCtx->TaskWatchdogTimer,
                                        WDF_REL_TIMEOUT_IN_MS(pollMs));
                }
                WlanNotifyAllTxQueues(devCtx);
                if (rxQ != WDF_NO_HANDLE) {
                    NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
                }
            } else {
                WlanHandleS0ixColdFallbackPassive(devCtx, TRUE);
            }
        } else if (!devCtx->FwReady) {
            /* Stop watchdog & flush work item before rebuilding MsgBuf after D3 / cold sleep */
            if (devCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
                (void)WdfTimerStop(devCtx->TaskWatchdogTimer, TRUE);
            }
            if (devCtx->WdiWorkItem != WDF_NO_HANDLE) {
                WdfWorkItemFlush(devCtx->WdiWorkItem);
            }
            (void)WlanBringUpFirmwareAndRx(devCtx);
        }
        if (devCtx->FwReady && devCtx->MsgBuf.initialized) {
            WlanAckAndRearmMsiSerialized(devCtx);
        }
    }
    WlanPublishDiagRegistryEx(devCtx, TRUE);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    BOOLEAN wasQuiesced = devCtx->DeviceQuiesced;
    BOOLEAN wasFwActive = (devCtx->FwReady || devCtx->MsgBuf.initialized) ? TRUE : FALSE;

    /* S0ix / connected-standby retention: when entering non-final Dx with WoWLAN/PNO/link
     * active and retention enabled, arm WoWLAN and keep firmware/MsgBuf live for warm resume. */
    if (TargetState != WdfPowerDeviceD3Final &&
        devCtx->S0ixRetentionEnabled &&
        !wasQuiesced &&
        wasFwActive &&
        (devCtx->S0ixRetained || devCtx->ActiveWolMask != 0UL ||
         devCtx->PnoActive || devCtx->Connected)) {
        int16_t fwSt = 0;
        ULONG wolMask = devCtx->ActiveWolMask;
        if (devCtx->Connected) {
            wolMask |= (ULONG)(BRCM_WOWL_DISASSOC | BRCM_WOWL_BCN_LOSS | BRCM_WOWL_GTK_FAILURE);
        }
        if (wolMask != 0UL && !devCtx->S0ixRetained) {
            (void)WlanSyncIovarSetU32(devCtx, "wowl", (uint32_t)wolMask,
                                      APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
            (void)WlanSyncIovarSetU32(devCtx, "wowl_activate", 1U,
                                      APPLE_WLAN_STARTUP_IOCTL_MS, &fwSt);
        }
        devCtx->DeviceQuiesced = TRUE;
        devCtx->S0ixRetained   = TRUE;
        (void)KeSetEvent(&devCtx->IoctlCompleteEvent, IO_NO_INCREMENT, FALSE);
        (void)KeSetEvent(&devCtx->FlowRingEvent, IO_NO_INCREMENT, FALSE);
        if (devCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
            (void)WdfTimerStop(devCtx->TaskWatchdogTimer, TRUE);
        }
        if (devCtx->WdiWorkItem != WDF_NO_HANDLE) {
            WdfWorkItemFlush(devCtx->WdiWorkItem);
        }
        WdfSpinLockAcquire(devCtx->HwLock);
        if (devCtx->Interrupt != WDF_NO_HANDLE) {
            WdfInterruptAcquireLock(devCtx->Interrupt);
            brcm_msgbuf_irq_disable(&devCtx->MsgBuf);
            WdfInterruptReleaseLock(devCtx->Interrupt);
        } else {
            brcm_msgbuf_irq_disable(&devCtx->MsgBuf);
        }
        WdfSpinLockRelease(devCtx->HwLock);
        return STATUS_SUCCESS;
    }

    devCtx->S0ixRetained = FALSE;

    /* Mark quiesced & wake any blocked synchronous IOCTL / FlowRing waiters first */
    devCtx->DeviceQuiesced = TRUE;
    InterlockedExchange(&devCtx->DiagStopping, 1);
    (void)KeSetEvent(&devCtx->IoctlCompleteEvent, IO_NO_INCREMENT, FALSE);
    (void)KeSetEvent(&devCtx->FlowRingEvent, IO_NO_INCREMENT, FALSE);

    /* Stop passive task watchdog timer & drain PASSIVE_LEVEL WdiWorkItem cleanly */
    if (devCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
        (void)WdfTimerStop(devCtx->TaskWatchdogTimer, TRUE);
    }
    if (devCtx->WdiWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemEnqueue(devCtx->WdiWorkItem);
        WdfWorkItemFlush(devCtx->WdiWorkItem);
    }
    WlanAbortPendingWdiTasks(devCtx, NDIS_STATUS_REQUEST_ABORTED);
    WlanRemoveWifiPeerPassive(devCtx);

    /* Wait for any in-flight WinPE diagnostic IOCTL to release hardware */
    if (g_WlanDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        WdfWaitLockRelease(g_WlanDiagLock);
    }

    if (!wasQuiesced && wasFwActive) {
        WlanTeardownTxFlowRingSyncPassive(devCtx, 100U);
    }

    /* Synchronize with HwLock + DIRQL ISR before quiescing MsgBuf */
    WlanSetFwReadySerialized(devCtx, FALSE, FALSE);
    devCtx->RadioBroughtUp = FALSE;

    /* Quiesce MsgBuf DMA/interrupts cleanly without halting the AXI backplane core
     * (halting ARM/AXI via brcm_chip_reset_for_fw during D0Exit can wedge BAR0 across
     * warm restarts / PnP hot-swaps unless WL_REG_ON is power-cycled). */
    if (!wasQuiesced && wasFwActive) {
        (void)brcm_msgbuf_quiesce(&devCtx->MsgBuf);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    BOOLEAN wasQuiesced = devCtx->DeviceQuiesced;

    devCtx->DeviceQuiesced = TRUE;
    InterlockedExchange(&devCtx->DiagStopping, 1);
    (void)KeSetEvent(&devCtx->IoctlCompleteEvent, IO_NO_INCREMENT, FALSE);
    (void)KeSetEvent(&devCtx->FlowRingEvent, IO_NO_INCREMENT, FALSE);

    /* Stop passive task watchdog timer & drain WdiWorkItem before tearing down hardware */
    if (devCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
        (void)WdfTimerStop(devCtx->TaskWatchdogTimer, TRUE);
    }
    if (devCtx->WdiWorkItem != WDF_NO_HANDLE) {
        WdfWorkItemEnqueue(devCtx->WdiWorkItem);
        WdfWorkItemFlush(devCtx->WdiWorkItem);
    }
    if (!wasQuiesced) {
        WlanAbortPendingWdiTasks(devCtx, NDIS_STATUS_REQUEST_ABORTED);
    }
    WlanRemoveWifiPeerPassive(devCtx);

    /* Detach active diagnostic pointer before touching BAR0/BAR2 or unmapping hardware */
    if (g_WlanDiagLock != WDF_NO_HANDLE) {
        (void)WdfWaitLockAcquire(g_WlanDiagLock, NULL);
        if (g_ActiveWlanDevCtx == devCtx) {
            g_ActiveWlanDevCtx = NULL;
        }
        WdfWaitLockRelease(g_WlanDiagLock);
    }

    BOOLEAN wasFwActive = (devCtx->FwReady || devCtx->MsgBuf.initialized) ? TRUE : FALSE;

    WlanSetFwReadySerialized(devCtx, FALSE, FALSE);
    devCtx->RadioBroughtUp = FALSE;

    /* Never touch BAR0/BAR2 MMIO if D0Exit already quiesced or firmware was never active */
    if (!wasQuiesced && wasFwActive) {
        (void)brcm_msgbuf_quiesce(&devCtx->MsgBuf);
    }
    /* Issue PCIe Function-Level Reset while preserving BARs/Command so warm
     * pnputil /restart-device starts from a clean CA7/D11/BAR2 state without
     * wiping pci.sys BAR programming. */
    if (wasFwActive && devCtx->BrcmDev.initialized && devCtx->HasPciBusIf &&
        devCtx->PciBusIf.GetBusData != NULL && devCtx->PciBusIf.SetBusData != NULL) {
        ULONG savedBars[6] = { 0U, 0U, 0U, 0U, 0U, 0U };
        USHORT savedCmd = 0U;
        ULONG savedCacheLat = 0U;
        ULONG savedIntLine = 0U;
        BOOLEAN savedOk =
            (devCtx->PciBusIf.GetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                         savedBars, 0x10U, sizeof(savedBars)) == sizeof(savedBars)) &&
            (devCtx->PciBusIf.GetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                         &savedCmd, 0x04U, sizeof(savedCmd)) == sizeof(savedCmd)) &&
            (savedCmd != 0xFFFFU);
        (void)devCtx->PciBusIf.GetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                          &savedCacheLat, 0x0CU, sizeof(savedCacheLat));
        (void)devCtx->PciBusIf.GetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                          &savedIntLine, 0x3CU, sizeof(savedIntLine));
        if (savedOk) {
            brcm_status_t flrSt = brcm_pcie_flr(&devCtx->BrcmDev);
            if (flrSt == BRCM_OK) {
                (void)devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                                  savedBars, 0x10U, sizeof(savedBars));
                (void)devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                                  &savedCacheLat, 0x0CU, sizeof(savedCacheLat));
                (void)devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                                  &savedIntLine, 0x3CU, sizeof(savedIntLine));
                (void)devCtx->PciBusIf.SetBusData(devCtx->PciBusIf.Context, PCI_WHICHSPACE_CONFIG,
                                                  &savedCmd, 0x04U, sizeof(savedCmd));
                WlanEnsurePciCommandEnabled(devCtx);
                (void)brcm_pcie_sync_bar2_config(&devCtx->BrcmDev);
            }
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL,
                       "AppleWlanBt: ReleaseHardware PCIe FLR rc=%d (bars restored)\n",
                       (int)flrSt);
        }
    }
    devCtx->BrcmDev.initialized = false;
    WlanFreeRegulatoryBlobs(devCtx);

    /* Unmap EL2 PCIe DART IOVAs BEFORE deleting common buffers & DMA enabler */
    if (devCtx->TxSlabDartMapped && devCtx->TxSlabIova != 0ULL && devCtx->TxSlabBytes > 0U) {
        (void)apple_pcie_dart_unmap(devCtx->TxSlabIova, devCtx->TxSlabBytes);
        devCtx->TxSlabDartMapped = FALSE;
    }
    if (devCtx->TxCommonBuf != WDF_NO_HANDLE) {
        WdfObjectDelete(devCtx->TxCommonBuf);
        devCtx->TxCommonBuf = WDF_NO_HANDLE;
    }
    devCtx->TxSlabVa    = NULL;
    devCtx->TxSlabPa    = 0ULL;
    devCtx->TxSlabIova  = 0ULL;
    devCtx->TxSlabBytes = 0U;
    RtlZeroMemory(devCtx->TxSlotBusy, sizeof(devCtx->TxSlotBusy));
    RtlZeroMemory(devCtx->TxSlotOwner, sizeof(devCtx->TxSlotOwner));
    devCtx->TxSlotCursor = 0U;

    if (devCtx->RxSlabDartMapped && devCtx->RxSlabIova != 0ULL && devCtx->RxSlabBytes > 0U) {
        (void)apple_pcie_dart_unmap(devCtx->RxSlabIova, devCtx->RxSlabBytes);
        devCtx->RxSlabDartMapped = FALSE;
    }
    if (devCtx->RxCommonBuf != WDF_NO_HANDLE) {
        WdfObjectDelete(devCtx->RxCommonBuf);
        devCtx->RxCommonBuf = WDF_NO_HANDLE;
    }
    devCtx->RxSlabVa    = NULL;
    devCtx->RxSlabPa    = 0ULL;
    devCtx->RxSlabIova  = 0ULL;
    devCtx->RxSlabBytes = 0U;

    if (devCtx->RingPoolDartMapped && devCtx->RingPoolIova != 0ULL && devCtx->RingPoolBytes > 0U) {
        (void)apple_pcie_dart_unmap(devCtx->RingPoolIova, devCtx->RingPoolBytes);
        devCtx->RingPoolDartMapped = FALSE;
    }
    if (devCtx->RingCommonBuf != WDF_NO_HANDLE) {
        WdfObjectDelete(devCtx->RingCommonBuf);
        devCtx->RingCommonBuf = WDF_NO_HANDLE;
    }
    devCtx->RingPoolVa    = NULL;
    devCtx->RingPoolPa    = 0ULL;
    devCtx->RingPoolIova  = 0ULL;
    devCtx->RingPoolBytes = 0U;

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
    if (devCtx->BssCachePrev != NULL) {
        ExFreePoolWithTag(devCtx->BssCachePrev, APPLE_WLAN_POOL_TAG);
        devCtx->BssCachePrev = NULL;
    }

    if (devCtx->HasPciBusIf && devCtx->PciBusIf.InterfaceDereference != NULL) {
        devCtx->PciBusIf.InterfaceDereference(devCtx->PciBusIf.Context);
        devCtx->HasPciBusIf = FALSE;
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * WiFiCx Control Path: EvtWificxDeviceSendCommand -> brcm_msgbuf IOCTLs
 * ========================================================================== */

static VOID WlanSendWdiIndication(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ UINT16 MsgId,
    _In_ UINT16 PortId,
    _In_ UINT32 TransactionId,
    _In_ NDIS_STATUS WdiStatus,
    _In_reads_bytes_opt_(TlvLen) const uint8_t *TlvBuf,
    _In_ SIZE_T TlvLen)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }
    if (TlvLen > APPLE_WLAN_MAX_WDI_IND_BYTES) {
        return;
    }

    SIZE_T totalBytes = sizeof(WDI_MESSAGE_HEADER) + TlvLen;
    if (totalBytes < sizeof(WDI_MESSAGE_HEADER)) {
        return;
    }
    WDFMEMORY indMem = WDF_NO_HANDLE;
    PVOID indBuf = NULL;
    NTSTATUS memSt = WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES,
                                     NonPagedPoolNx,
                                     APPLE_WLAN_POOL_TAG,
                                     totalBytes,
                                     &indMem,
                                     &indBuf);
    if (!NT_SUCCESS(memSt) || indBuf == NULL) {
        if (indMem != WDF_NO_HANDLE) {
            WdfObjectDelete(indMem);
        }
        return;
    }

    RtlZeroMemory(indBuf, totalBytes);
    PWDI_MESSAGE_HEADER indHdr = (PWDI_MESSAGE_HEADER)indBuf;
    indHdr->PortId        = PortId;
    indHdr->TransactionId = TransactionId;
    indHdr->Status        = WdiStatus;
    if (TlvBuf != NULL && TlvLen > 0U) {
        RtlCopyMemory((PUCHAR)indBuf + sizeof(WDI_MESSAGE_HEADER), TlvBuf, TlvLen);
    }

    WifiDeviceReceiveIndication(DevCtx->WdfDevice, MsgId, indMem);
    WdfObjectDelete(indMem);
}

static VOID WlanEmitBssEntryListIndication(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }

    PUCHAR tlvScratch = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                APPLE_WLAN_MAX_WDI_IND_BYTES,
                                                APPLE_WLAN_POOL_TAG);
    if (tlvScratch == NULL) {
        return;
    }

    uint32_t startIdx = 0U;
    for (uint32_t chunk = 0U; chunk < BRCM_MAX_SCAN_BSSS; chunk++) {
        size_t tlvBytes = 0U;
        uint32_t nextIdx = 0U;
        uint32_t totalCount = 0U;
        UINT16 portId = 0U;

        WdfSpinLockAcquire(DevCtx->HwLock);
        portId     = DevCtx->ActiveScanPortId;
        totalCount = (DevCtx->BssCache.count < BRCM_MAX_SCAN_BSSS)
                         ? DevCtx->BssCache.count
                         : BRCM_MAX_SCAN_BSSS;
        if (chunk == 0U && DevCtx->LastSecBcnFullHex[0] == '\0') {
            /* Auto-snapshot first School* (or first RSN) BSS Beacon IEs for instant diagnostics */
            const brcm_bss_entry_t *pick = NULL;
            for (uint32_t bi = 0U; bi < totalCount; bi++) {
                const brcm_bss_entry_t *e = &DevCtx->BssCache.entries[bi];
                if (!e->valid || e->ie_len < 2U) {
                    continue;
                }
                if (e->ssid_len >= 6U &&
                    e->ssid[0] == 'S' && e->ssid[1] == 'c' && e->ssid[2] == 'h' &&
                    e->ssid[3] == 'o' && e->ssid[4] == 'o' && e->ssid[5] == 'l') {
                    pick = e;
                    break;
                }
                if (pick == NULL && (WlanDiagParseSecurityFlags(e) & 0x02U) != 0U) {
                    pick = e;
                }
            }
            if (pick != NULL) {
                WlanFormatIeTagSummary(pick->ie_data, pick->ie_len,
                                       DevCtx->LastSecBcnTags,
                                       sizeof(DevCtx->LastSecBcnTags));
                WlanFormatBytesHex(pick->ie_data, pick->ie_len,
                                   DevCtx->LastSecBcnFullHex,
                                   sizeof(DevCtx->LastSecBcnFullHex));
                WlanFormatSecurityIesHex(pick->ie_data, pick->ie_len,
                                         DevCtx->LastSecBcnRsnHex,
                                         sizeof(DevCtx->LastSecBcnRsnHex));
            }
        }
        if (startIdx < totalCount) {
            (void)brcm_wdi_build_bss_entry_list_range(&DevCtx->BssCache,
                                                      startIdx,
                                                      tlvScratch,
                                                      APPLE_WLAN_MAX_WDI_IND_BYTES,
                                                      &tlvBytes,
                                                      &nextIdx);
        } else {
            nextIdx = totalCount;
        }
        WdfSpinLockRelease(DevCtx->HwLock);

        if (tlvBytes > 0U) {
            WlanSendWdiIndication(DevCtx,
                                  WDI_INDICATION_BSS_ENTRY_LIST,
                                  portId,
                                  0U,
                                  NDIS_STATUS_SUCCESS,
                                  tlvScratch,
                                  (SIZE_T)tlvBytes);
        }
        if (nextIdx <= startIdx || nextIdx >= totalCount) {
            break;
        }
        startIdx = nextIdx;
    }

    ExFreePoolWithTag(tlvScratch, APPLE_WLAN_POOL_TAG);
}

static VOID WlanFlushPendingWdiIndications(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || DevCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }

    ULONG flags = 0UL;
    UINT32 scanTxId = 0U, connTxId = 0U, discTxId = 0U;
    UINT16 scanPort = 0U, scanMsgId = WDI_TASK_SCAN, connPort = 0U, connMsgId = WDI_TASK_CONNECT, discPort = 0U;
    NDIS_STATUS scanSt = NDIS_STATUS_SUCCESS;
    NDIS_STATUS connSt = NDIS_STATUS_SUCCESS;
    UCHAR bssid[6];
    UCHAR ssid[BRCM_MSGBUF_MAX_SSID_LEN];
    UINT8 ssidLen = 0U;
    UINT32 authAlgo = BRCM_WDI_AUTH_OPEN;
    UINT32 cipherAlgo = BRCM_WDI_CIPHER_NONE;
    UINT32 assocStatus = 0U;
    UINT32 disassocReason = 0U;
    UINT8 channel = 0U;
    INT16 rssi = -55;
    BOOLEAN linkUp = FALSE;
    BOOLEAN startDataPoll = FALSE;
    BOOLEAN kickWork = FALSE;

    RtlZeroMemory(bssid, sizeof(bssid));
    RtlZeroMemory(ssid, sizeof(ssid));

    WdfSpinLockAcquire(DevCtx->HwLock);
    flags = DevCtx->PendingWdiIndFlags;
    DevCtx->PendingWdiIndFlags = 0UL;
    kickWork = ((DevCtx->WorkQueueCount > 0U || DevCtx->FwRecoveryPending) &&
                !DevCtx->DeviceQuiesced)
                   ? TRUE
                   : FALSE;

    if ((flags & APPLE_WLAN_IND_SCAN_COMPLETE) != 0UL) {
        scanTxId  = DevCtx->ActiveScanTxId;
        scanPort  = DevCtx->ActiveScanPortId;
        scanMsgId = (DevCtx->ActiveScanMsgId != 0U) ? DevCtx->ActiveScanMsgId : WDI_TASK_SCAN;
        scanSt    = DevCtx->PendingScanStatus;
        DevCtx->ScanTaskPending       = FALSE;
        DevCtx->ActiveScanTxId        = 0U;
        DevCtx->ScanIoctlTransId      = 0U;
        DevCtx->ScanTaskDeadlineTicks = 0ULL;
    }
    if ((flags & (APPLE_WLAN_IND_ASSOC_RESULT | APPLE_WLAN_IND_CONNECT_COMPLETE |
                  APPLE_WLAN_IND_LINK_STATE | APPLE_WLAN_IND_DISASSOC)) != 0UL) {
        connPort = (DevCtx->ActiveConnectPortId != 0U)
                       ? DevCtx->ActiveConnectPortId
                       : DevCtx->StationPortId;
        discPort = (DevCtx->ActiveDisconnectPortId != 0U)
                       ? DevCtx->ActiveDisconnectPortId
                       : DevCtx->StationPortId;
        RtlCopyMemory(bssid, DevCtx->ConnectedBssid, sizeof(bssid));
        ssidLen = DevCtx->TargetSsidLen;
        if (ssidLen > BRCM_MSGBUF_MAX_SSID_LEN) {
            ssidLen = BRCM_MSGBUF_MAX_SSID_LEN;
        }
        if (ssidLen > 0U) {
            RtlCopyMemory(ssid, DevCtx->TargetSsid, ssidLen);
        }
        authAlgo       = DevCtx->TargetAuthAlgo;
        cipherAlgo     = DevCtx->TargetCipherAlgo;
        assocStatus    = DevCtx->AssocStatus;
        disassocReason = DevCtx->LastDisassocReason;
        channel        = DevCtx->ConnectedChannel;
        rssi           = (DevCtx->ConnectedRssi != 0) ? DevCtx->ConnectedRssi : -55;
        linkUp         = DevCtx->LinkUp;

        if ((DevCtx->Connected || DevCtx->LinkUp) && !DevCtx->DeviceQuiesced) {
            startDataPoll = TRUE;
        }
    }
    if ((flags & APPLE_WLAN_IND_CONNECT_COMPLETE) != 0UL) {
        connTxId  = DevCtx->ActiveConnectTxId;
        connPort  = DevCtx->ActiveConnectPortId;
        connMsgId = (DevCtx->ActiveConnectMsgId != 0U) ? DevCtx->ActiveConnectMsgId : WDI_TASK_CONNECT;
        connSt    = DevCtx->PendingConnectStatus;
        DevCtx->ConnectTaskPending       = FALSE;
        DevCtx->ActiveConnectTxId        = 0U;
        DevCtx->ConnectIoctlTransId      = 0U;
        DevCtx->ConnectTaskDeadlineTicks = 0ULL;
    }
    if ((flags & APPLE_WLAN_IND_DISCONNECT_COMPLETE) != 0UL) {
        discTxId = DevCtx->ActiveDisconnectTxId;
        discPort = DevCtx->ActiveDisconnectPortId;
        DevCtx->DisconnectTaskPending = FALSE;
        DevCtx->ActiveDisconnectTxId  = 0U;
    }
    WdfSpinLockRelease(DevCtx->HwLock);

    if (kickWork && DevCtx->WdiWorkItem != WDF_NO_HANDLE && !DevCtx->DeviceQuiesced) {
        WdfWorkItemEnqueue(DevCtx->WdiWorkItem);
    }

    if (flags == 0UL) {
        return;
    }

    if ((flags & APPLE_WLAN_IND_BSS_LIST) != 0UL) {
        WlanEmitBssEntryListIndication(DevCtx);
    }

    if ((flags & APPLE_WLAN_IND_SCAN_COMPLETE) != 0UL && scanTxId != 0U) {
        /* WiFiCx M4 task completion uses the original WDI_TASK_* command MessageId */
        WlanSendWdiIndication(DevCtx,
                              scanMsgId,
                              scanPort,
                              scanTxId,
                              scanSt,
                              NULL,
                              0U);
    }

    if ((flags & APPLE_WLAN_IND_ASSOC_RESULT) != 0UL) {
        WlanEmitAssocResultPassive(DevCtx,
                                   connPort,
                                   bssid,
                                   ssid,
                                   ssidLen,
                                   authAlgo,
                                   cipherAlgo,
                                   assocStatus,
                                   channel);
    }

    if ((flags & APPLE_WLAN_IND_LINK_STATE) != 0UL) {
        WlanEmitLinkStateChangePassive(DevCtx, connPort, linkUp, bssid, channel, rssi);
    }

    if ((flags & APPLE_WLAN_IND_CONNECT_COMPLETE) != 0UL && connTxId != 0U) {
        /* WiFiCx M4 task completion for WDI_TASK_CONNECT / WDI_TASK_ROAM */
        WlanSendWdiIndication(DevCtx,
                              connMsgId,
                              connPort,
                              connTxId,
                              connSt,
                              NULL,
                              0U);
    }

    if ((flags & APPLE_WLAN_IND_DISASSOC) != 0UL) {
        uint8_t tlvBuf[64];
        size_t tlvLen = 0U;
        if (brcm_wdi_build_disassociation(bssid,
                                          disassocReason,
                                          true,
                                          tlvBuf,
                                          sizeof(tlvBuf),
                                          &tlvLen) == BRCM_OK) {
            WlanSendWdiIndication(DevCtx,
                                  WDI_INDICATION_DISASSOCIATION,
                                  discPort,
                                  0U,
                                  NDIS_STATUS_SUCCESS,
                                  tlvBuf,
                                  (SIZE_T)tlvLen);
        }
    }

    if ((flags & APPLE_WLAN_IND_DISCONNECT_COMPLETE) != 0UL && discTxId != 0U) {
        /* WiFiCx M4 task completion for WDI_TASK_DISCONNECT */
        WlanSendWdiIndication(DevCtx,
                              WDI_TASK_DISCONNECT,
                              discPort,
                              discTxId,
                              NDIS_STATUS_SUCCESS,
                              NULL,
                              0U);
    }

    if (startDataPoll && DevCtx->TaskWatchdogTimer != WDF_NO_HANDLE && !DevCtx->DeviceQuiesced) {
        ULONG pollMs = (InterlockedCompareExchange(&DevCtx->MsiCount, 0, 0) > 0)
                           ? APPLE_WLAN_DATAPATH_STALL_POLL_MS
                           : APPLE_WLAN_DATAPATH_POLL_MS;
        (void)WdfTimerStart(DevCtx->TaskWatchdogTimer,
                            WDF_REL_TIMEOUT_IN_MS(pollMs));
    }
}

static VOID WlanAbortPendingWdiTasksLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ NDIS_STATUS AbortStatus)
{
    if (DevCtx->ScanTaskPending) {
        if (DevCtx->ScanIoctlTransId != 0U && DevCtx->MsgBuf.initialized) {
            brcm_msgbuf_ioctl_cancel(&DevCtx->MsgBuf, DevCtx->ScanIoctlTransId);
        }
        DevCtx->ScanIoctlTransId          = 0U;
        DevCtx->ScanTaskDeadlineTicks     = 0ULL;
        DevCtx->BssCache.scan_in_progress = false;
        DevCtx->BssCache.scan_complete    = true;
        DevCtx->PendingScanStatus         = AbortStatus;
        DevCtx->PendingWdiIndFlags       |= APPLE_WLAN_IND_SCAN_COMPLETE;
    }
    if (DevCtx->ConnectTaskPending) {
        if (DevCtx->ConnectIoctlTransId != 0U && DevCtx->MsgBuf.initialized) {
            brcm_msgbuf_ioctl_cancel(&DevCtx->MsgBuf, DevCtx->ConnectIoctlTransId);
        }
        DevCtx->ConnectIoctlTransId      = 0U;
        DevCtx->ConnectTaskDeadlineTicks = 0ULL;
        DevCtx->PendingConnectStatus     = AbortStatus;
        DevCtx->PendingWdiIndFlags      |= APPLE_WLAN_IND_CONNECT_COMPLETE;
    }
}

static VOID WlanAbortPendingWdiTasks(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ NDIS_STATUS AbortStatus)
{
    if (DevCtx == NULL || DevCtx->HwLock == WDF_NO_HANDLE) {
        return;
    }
    WdfSpinLockAcquire(DevCtx->HwLock);
    WlanAbortPendingWdiTasksLocked(DevCtx, AbortStatus);
    WdfSpinLockRelease(DevCtx->HwLock);

    WlanFlushPendingWdiIndications(DevCtx);
}

_Use_decl_annotations_
VOID AppleWlanEvtTaskWatchdogTimer(WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    if (device == WDF_NO_HANDLE) {
        return;
    }
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(device);
    if (devCtx == NULL) {
        return;
    }

    ULONGLONG nowTicks = KeQueryInterruptTime();
    BOOLEAN needRearm = FALSE;
    ULONG rearmMs = APPLE_WLAN_TASK_POLL_MS;
    BOOLEAN publishDiag = FALSE;
    BOOLEAN wakeDataQueues = FALSE;
    BOOLEAN fwTrapped = FALSE;
    NETPACKETQUEUE rxQ = WDF_NO_HANDLE;

    WdfSpinLockAcquire(devCtx->HwLock);
    rxQ = devCtx->RxQueue;
    BOOLEAN rxQueueExists = (rxQ != WDF_NO_HANDLE) ? TRUE : FALSE;
    if (devCtx->RxQueueCancelled) {
        rxQ = WDF_NO_HANDLE; /* never notify a cancelled queue; frames wait in the D2H ring */
    }
    if (!devCtx->DeviceQuiesced && devCtx->FwReady && devCtx->MsgBuf.initialized) {
        /* Retry any pending IOCTLRESP / EVENT_BUF / RXBUF reposts and poll control ring */
        (void)WlanRetryPendingRepostsLocked(devCtx, TRUE);
        WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);

        /* Throttle BAR2 MMIO firmware-trap checks to a slow 1.5 s interval instead of
         * hitting PCIe BAR2 on every DPC or 10 ms tick. */
        BOOLEAN dueTrapCheck = (devCtx->LastFwTrapCheckTicks == 0ULL ||
                                (nowTicks - devCtx->LastFwTrapCheckTicks) >=
                                    ((ULONGLONG)APPLE_WLAN_FW_TRAP_CHECK_MS * 10000ULL))
                                   ? TRUE
                                   : FALSE;
        if (dueTrapCheck) {
            devCtx->LastFwTrapCheckTicks = nowTicks;
            if (WlanDetectFwTrapLocked(devCtx)) {
                fwTrapped = TRUE;
            }
        }
        if (!fwTrapped) {
            if (!rxQueueExists) {
                WlanDiagPumpRxLocked(devCtx);
            } else {
                BOOLEAN msiLive = (InterlockedCompareExchange(&devCtx->MsiCount, 0, 0) > 0)
                                      ? TRUE
                                      : FALSE;
                BOOLEAN hasUnread = (brcm_msgbuf_ring_has_unread(&devCtx->MsgBuf,
                                                                 BRCM_RING_D2H_RX_COMPLETE) ||
                                     brcm_msgbuf_ring_has_unread(&devCtx->MsgBuf,
                                                                 BRCM_RING_D2H_TX_COMPLETE) ||
                                     (devCtx->AssocIndicated && devCtx->EapolRxHold.count > 0U))
                                        ? TRUE
                                        : FALSE;
                if (!msiLive || hasUnread) {
                    wakeDataQueues = TRUE;
                }
            }
            /* Deliver partial BSS batches progressively during active scan */
            if (devCtx->ScanTaskPending && devCtx->BssCache.count > devCtx->LastIndicatedBssCount) {
                devCtx->LastIndicatedBssCount = devCtx->BssCache.count;
                devCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_BSS_LIST;
            }
        }
    }

    if (devCtx->ScanTaskPending &&
        (devCtx->DeviceQuiesced || !devCtx->FwReady || nowTicks >= devCtx->ScanTaskDeadlineTicks)) {
        if (devCtx->ScanIoctlTransId != 0U && devCtx->MsgBuf.initialized) {
            brcm_msgbuf_ioctl_cancel(&devCtx->MsgBuf, devCtx->ScanIoctlTransId);
        }
        devCtx->ScanIoctlTransId          = 0U;
        devCtx->BssCache.scan_in_progress = false;
        devCtx->BssCache.scan_complete    = true;
        if (devCtx->BssCache.count > 0U) {
            devCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_BSS_LIST;
        }
        devCtx->PendingScanStatus   = devCtx->DeviceQuiesced ? NDIS_STATUS_REQUEST_ABORTED
                                                             : NDIS_STATUS_SUCCESS;
        devCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_SCAN_COMPLETE;
        publishDiag = TRUE;
    }

    BOOLEAN assocWorkQueued = (devCtx->Connected || devCtx->AssocFailed) ? TRUE : FALSE;
    if (devCtx->ConnectTaskPending &&
        (devCtx->DeviceQuiesced || !devCtx->FwReady ||
         (!assocWorkQueued && nowTicks >= devCtx->ConnectTaskDeadlineTicks))) {
        if (devCtx->ConnectIoctlTransId != 0U && devCtx->MsgBuf.initialized) {
            brcm_msgbuf_ioctl_cancel(&devCtx->MsgBuf, devCtx->ConnectIoctlTransId);
        }
        devCtx->ConnectIoctlTransId  = 0U;
        devCtx->AssocFailed          = TRUE;
        devCtx->AssocStatus          = BRCM_E_STATUS_TIMEOUT;
        devCtx->PendingConnectStatus = devCtx->DeviceQuiesced ? NDIS_STATUS_REQUEST_ABORTED
                                                              : NDIS_STATUS_FAILURE;
        devCtx->PendingWdiIndFlags  |= (APPLE_WLAN_IND_ASSOC_RESULT |
                                        APPLE_WLAN_IND_CONNECT_COMPLETE);
        publishDiag = TRUE;
    }

    BOOLEAN scanDoneNow  = ((devCtx->PendingWdiIndFlags & APPLE_WLAN_IND_SCAN_COMPLETE) != 0UL);
    BOOLEAN connDoneNow  = ((devCtx->PendingWdiIndFlags & APPLE_WLAN_IND_CONNECT_COMPLETE) != 0UL);
    BOOLEAN needKickWork = ((devCtx->WorkQueueCount > 0U || devCtx->FwRecoveryPending) &&
                            !devCtx->DeviceQuiesced)
                               ? TRUE
                               : FALSE;
    if (scanDoneNow || connDoneNow || devCtx->DiagPublishRequested) {
        devCtx->DiagPublishRequested = FALSE;
        publishDiag = TRUE;
    }

    if (!devCtx->DeviceQuiesced && devCtx->FwReady && !fwTrapped) {
        BOOLEAN datapathPoll = (devCtx->Connected || devCtx->LinkUp) ? TRUE : FALSE;
        if (datapathPoll) {
            /* Once MSI is live, relax from 10 ms continuous polling to a 250 ms stall
             * detector so gaming traffic sees zero periodic DISPATCH_LEVEL timer jitter. */
            BOOLEAN msiLive = (InterlockedCompareExchange(&devCtx->MsiCount, 0, 0) > 0)
                                  ? TRUE
                                  : FALSE;
            needRearm = TRUE;
            rearmMs   = msiLive ? APPLE_WLAN_DATAPATH_STALL_POLL_MS : APPLE_WLAN_DATAPATH_POLL_MS;
            if (!msiLive) {
                wakeDataQueues = TRUE;
            }
        } else if (devCtx->ConnectTaskPending && !connDoneNow) {
            needRearm = TRUE;
            rearmMs   = APPLE_WLAN_CONNECT_POLL_MS;
        } else if (devCtx->ScanTaskPending && !scanDoneNow) {
            needRearm = TRUE;
            rearmMs   = APPLE_WLAN_TASK_POLL_MS;
        }
    }
    WdfSpinLockRelease(devCtx->HwLock);

    /* Never hold HwLock across work kicks, WiFiCx indications, queue wakeups, registry writes, or timer re-arm */
    if (needKickWork) {
        WlanKickWorkItem(devCtx);
    }
    WlanFlushPendingWdiIndications(devCtx);

    if (wakeDataQueues && !devCtx->DeviceQuiesced && devCtx->FwReady) {
        WlanNotifyAllTxQueues(devCtx);
        if (rxQ != WDF_NO_HANDLE) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
        }
    }

    if (publishDiag && !devCtx->DeviceQuiesced) {
        WlanPublishDiagRegistry(devCtx);
    }

    if (needRearm && !devCtx->DeviceQuiesced && devCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
        (void)WdfTimerStart(devCtx->TaskWatchdogTimer,
                            WDF_REL_TIMEOUT_IN_MS(rearmMs));
    }
}

_Use_decl_annotations_
VOID AppleWlanEvtWificxSendCommand(WDFDEVICE Device, WIFIREQUEST SendRequest)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);
    UINT inLen = 0;
    UINT outLen = 0;
    PVOID buffer = WifiRequestGetInOutBuffer(SendRequest, &inLen, &outLen);
    UINT16 msgId = WifiRequestGetMessageId(SendRequest);
    NDIS_STATUS wdiStatus = NDIS_STATUS_SUCCESS;
    UINT bytesWritten = 0;
    UINT16 immIndMsgId = 0U;
    BOOLEAN emitRadioStatus = FALSE;
    BOOLEAN radioStateSnap = TRUE;
    BOOLEAN startWatchdog = FALSE;
    BOOLEAN deferRequestComplete = FALSE;
    BOOLEAN kickWork = FALSE;
    UINT32 staleScanTxId = 0U;
    UINT16 staleScanPort = 0U;
    UINT16 staleScanMsgId = WDI_TASK_SCAN;
    UINT32 staleConnTxId = 0U;
    UINT16 staleConnPort = 0U;

    if (buffer == NULL || inLen < sizeof(WDI_MESSAGE_HEADER)) {
        WifiRequestComplete(SendRequest, STATUS_INVALID_BUFFER_SIZE, 0);
        return;
    }
    if (outLen < sizeof(WDI_MESSAGE_HEADER)) {
        WifiRequestComplete(SendRequest, STATUS_BUFFER_TOO_SMALL, 0);
        return;
    }

    PWDI_MESSAGE_HEADER wdiHdr = (PWDI_MESSAGE_HEADER)buffer;
    UINT16 portId = wdiHdr->PortId;
    UINT32 wdiTxId = wdiHdr->TransactionId;
    const uint8_t *tlvBuf = (const uint8_t *)buffer + sizeof(WDI_MESSAGE_HEADER);
    size_t tlvLen = (inLen > sizeof(WDI_MESSAGE_HEADER))
                        ? (size_t)(inLen - sizeof(WDI_MESSAGE_HEADER))
                        : 0U;

    WdfSpinLockAcquire(devCtx->HwLock);
    (void)InterlockedIncrement(&devCtx->WdiCmdCount);
    devCtx->LastWdiMsgId = msgId;
    if (portId != 0U) {
        devCtx->StationPortId = portId;
    }
    if (devCtx->FwReady && devCtx->MsgBuf.initialized) {
        WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);
    }
    if (devCtx->FwReady && !devCtx->DeviceQuiesced) {
        switch (msgId) {
        case WDI_TASK_OPEN:
            if (!WlanDiagHasNonZeroMac(devCtx->MacAddress)) {
                if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_OPEN,
                                                msgId, portId, wdiTxId, TRUE, NULL)) {
                    kickWork = TRUE;
                }
            }
            immIndMsgId = msgId;
            break;

        case WDI_TASK_CLOSE:
#ifdef WDI_TASK_DELETE_PORT
        case WDI_TASK_DELETE_PORT:
#endif
            WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            immIndMsgId = msgId;
            break;

#ifdef WDI_TASK_SET_POWER_DX
        case WDI_TASK_SET_POWER_DX:
            WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_SET_POWER_DX,
                                            msgId, portId, wdiTxId, FALSE, NULL)) {
                kickWork = TRUE;
            } else {
                immIndMsgId = msgId;
            }
            break;
#endif

#ifdef WDI_TASK_SET_POWER_D0
        case WDI_TASK_SET_POWER_D0:
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_SET_POWER_D0,
                                            msgId, portId, wdiTxId, TRUE, NULL)) {
                kickWork = TRUE;
            } else {
                immIndMsgId = msgId;
            }
            break;
#endif

#ifdef WDI_SET_POWER_STATE
        case WDI_SET_POWER_STATE: {
            /* Property (M3 only, NO M4 for WDI_SET_POWER_STATE): map NDIS power state
             * TLV (WDI_TLV_POWER_STATE 0x0044) to Broadcom WLC_SET_PM cleanly! */
            uint32_t powerState = 1U; /* Default NdisDeviceStateD0 */
            (void)brcm_wdi_parse_power_state_req(tlvBuf, tlvLen, &powerState);
            UINT32 targetPm = devCtx->PowerSaveMode;
            if (powerState >= 4U) {
                targetPm = BRCM_PM_MAX;
                WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            } else if (powerState >= 2U) {
                targetPm = BRCM_PM_FAST;
                WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            }
            if (devCtx->WorkQueueCount < APPLE_WLAN_WORK_QUEUE_DEPTH) {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                slot->Kind          = APPLE_WLAN_WORK_SET_PM;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                slot->PmMode        = targetPm;
                slot->HeldRequest   = SendRequest;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork             = TRUE;
                deferRequestComplete = TRUE;
            }
            break;
        }
#endif

#ifdef WDI_ABORT_TASK
        case WDI_ABORT_TASK:
            /* Property (M3 only): immediately abort pending scan/connect tasks & emit their M4 */
            WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            break;
#endif

#ifdef WDI_TASK_ABORT_SCAN
        case WDI_TASK_ABORT_SCAN: {
            uint16_t abortSyncId = devCtx->NextScanSyncId;
            if (devCtx->ScanTaskPending) {
                if (devCtx->ScanIoctlTransId != 0U && devCtx->MsgBuf.initialized) {
                    brcm_msgbuf_ioctl_cancel(&devCtx->MsgBuf, devCtx->ScanIoctlTransId);
                }
                devCtx->ScanIoctlTransId          = 0U;
                devCtx->ScanTaskDeadlineTicks     = 0ULL;
                devCtx->BssCache.scan_in_progress = false;
                devCtx->BssCache.scan_complete    = true;
                devCtx->PendingScanStatus         = NDIS_STATUS_REQUEST_ABORTED;
                devCtx->PendingWdiIndFlags       |= APPLE_WLAN_IND_SCAN_COMPLETE;
            }
            if (devCtx->WorkQueueCount < APPLE_WLAN_WORK_QUEUE_DEPTH) {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                slot->Kind          = APPLE_WLAN_WORK_ABORT_SCAN;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                slot->ScanSyncId    = abortSyncId;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;
            } else {
                immIndMsgId = msgId;
            }
            break;
        }
#endif

#ifdef WDI_TASK_START_AP
        case WDI_TASK_START_AP: {
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                (void)brcm_wdi_parse_start_ap_req(tlvBuf, tlvLen, &slot->u.SoftAp);
                slot->Kind          = APPLE_WLAN_WORK_START_AP;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;
            }
            break;
        }
#endif

#ifdef WDI_TASK_STOP_AP
        case WDI_TASK_STOP_AP:
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_STOP_AP,
                                            msgId, portId, wdiTxId, FALSE, NULL)) {
                kickWork = TRUE;
            } else {
                immIndMsgId = msgId;
            }
            break;
#endif

#ifdef WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE
        case WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE: {
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                (void)brcm_wdi_parse_ap_assoc_resp_req(tlvBuf, tlvLen, &slot->u.ApAssocResp);
                slot->Kind          = APPLE_WLAN_WORK_SEND_AP_ASSOC_RESP;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;
            }
            break;
        }
#endif

#ifdef WDI_TASK_P2P_LISTEN
        case WDI_TASK_P2P_LISTEN: {
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                (void)brcm_wdi_parse_p2p_listen_req(tlvBuf, tlvLen, &slot->u.P2pListen);
                slot->Kind          = APPLE_WLAN_WORK_P2P_LISTEN;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;
            }
            break;
        }
#endif

#if defined(WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME) || \
    defined(WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME) || \
    defined(WDI_TASK_SEND_REQUEST_ACTION_FRAME) || \
    defined(WDI_TASK_SEND_RESPONSE_ACTION_FRAME)
#ifdef WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME
        case WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME:
#endif
#ifdef WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME
        case WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME:
#endif
#ifdef WDI_TASK_SEND_REQUEST_ACTION_FRAME
        case WDI_TASK_SEND_REQUEST_ACTION_FRAME:
#endif
#ifdef WDI_TASK_SEND_RESPONSE_ACTION_FRAME
        case WDI_TASK_SEND_RESPONSE_ACTION_FRAME:
#endif
        {
            BOOLEAN isResp = FALSE;
#ifdef WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME
            if (msgId == WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME) {
                isResp = TRUE;
            }
#endif
#ifdef WDI_TASK_SEND_RESPONSE_ACTION_FRAME
            if (msgId == WDI_TASK_SEND_RESPONSE_ACTION_FRAME) {
                isResp = TRUE;
            }
#endif
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                (void)brcm_wdi_parse_action_frame_req(tlvBuf, tlvLen,
                                                      isResp ? true : false,
                                                      &slot->u.ActionFrame);
                slot->Kind          = APPLE_WLAN_WORK_SEND_ACTION_FRAME;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;
            }
            break;
        }
#endif

#if defined(WDI_TASK_PNO) || defined(WDI_TASK_START_PNO) || defined(WDI_SET_NETWORK_LIST_OFFLOAD)
#ifdef WDI_TASK_PNO
        case WDI_TASK_PNO:
#endif
#ifdef WDI_TASK_START_PNO
        case WDI_TASK_START_PNO:
#endif
#ifdef WDI_SET_NETWORK_LIST_OFFLOAD
        case WDI_SET_NETWORK_LIST_OFFLOAD:
#endif
        {
            BOOLEAN isSetProp = FALSE;
#ifdef WDI_SET_NETWORK_LIST_OFFLOAD
            if (msgId == WDI_SET_NETWORK_LIST_OFFLOAD) {
                isSetProp = TRUE;
            }
#endif
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                (void)brcm_wdi_parse_pno_req(tlvBuf, tlvLen, &slot->u.Pno);
                slot->Kind          = APPLE_WLAN_WORK_PNO_START;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = isSetProp ? 0U : wdiTxId;
                if (isSetProp) {
                    slot->HeldRequest    = SendRequest;
                    deferRequestComplete = TRUE;
                }
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;
            }
            break;
        }
#endif

#ifdef WDI_TASK_STOP_PNO
        case WDI_TASK_STOP_PNO:
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_PNO_STOP,
                                            msgId, portId, wdiTxId, FALSE, NULL)) {
                kickWork = TRUE;
            } else {
                immIndMsgId = msgId;
            }
            break;
#endif

#ifdef WDI_SET_ADD_WOL_PATTERN
        case WDI_SET_ADD_WOL_PATTERN: {
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                if (brcm_wdi_parse_wol_pattern_req(tlvBuf, tlvLen, &slot->u.WolPattern) == BRCM_OK) {
                    slot->Kind          = APPLE_WLAN_WORK_WOL_ADD;
                    slot->MsgId         = msgId;
                    slot->PortId        = portId;
                    slot->TransactionId = wdiTxId;
                    slot->HeldRequest   = SendRequest;
                    devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                    devCtx->WorkQueueCount++;
                    kickWork             = TRUE;
                    deferRequestComplete = TRUE;
                } else {
                    wdiStatus = NDIS_STATUS_INVALID_DATA;
                }
            }
            break;
        }
#endif

#ifdef WDI_SET_REMOVE_WOL_PATTERN
        case WDI_SET_REMOVE_WOL_PATTERN: {
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                uint32_t patId = 0U;
                if (brcm_wdi_parse_wol_remove_req(tlvBuf, tlvLen, &patId) == BRCM_OK) {
                    PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                    RtlZeroMemory(slot, sizeof(*slot));
                    slot->Kind          = APPLE_WLAN_WORK_WOL_REMOVE;
                    slot->MsgId         = msgId;
                    slot->PortId        = portId;
                    slot->TransactionId = wdiTxId;
                    slot->PatternId     = patId;
                    slot->HeldRequest   = SendRequest;
                    devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                    devCtx->WorkQueueCount++;
                    kickWork             = TRUE;
                    deferRequestComplete = TRUE;
                }
            }
            break;
        }
#endif

#ifdef WDI_SET_SAE_AUTH_PARAMS
        case WDI_SET_SAE_AUTH_PARAMS: {
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                if (brcm_wdi_parse_sae_auth_params(tlvBuf, tlvLen, &slot->u.Sae) == BRCM_OK) {
                    slot->Kind          = APPLE_WLAN_WORK_SAE_AUTH_PARAMS;
                    slot->MsgId         = msgId;
                    slot->PortId        = portId;
                    slot->TransactionId = wdiTxId;
                    slot->HeldRequest   = SendRequest;
                    devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                    devCtx->WorkQueueCount++;
                    kickWork             = TRUE;
                    deferRequestComplete = TRUE;
                } else {
                    wdiStatus = NDIS_STATUS_INVALID_DATA;
                }
            }
            break;
        }
#endif

#ifdef WDI_TASK_CREATE_PORT
        case WDI_TASK_CREATE_PORT:
#endif
#ifdef WDI_TASK_CHANGE_OPERATION_MODE
        case WDI_TASK_CHANGE_OPERATION_MODE:
#endif
#ifdef WDI_TASK_DELETE_PEER_STATE
        case WDI_TASK_DELETE_PEER_STATE:
#endif
#ifdef WDI_TASK_UPDATE_CONNECTION_STATE
        case WDI_TASK_UPDATE_CONNECTION_STATE:
#endif
#ifdef WDI_TASK_SET_ADAPTER_CAPABILITIES
        case WDI_TASK_SET_ADAPTER_CAPABILITIES:
#endif
#ifdef WDI_TASK_SEND_COMPLETE_INDICATION
        case WDI_TASK_SEND_COMPLETE_INDICATION:
#endif
#ifdef WDI_TASK_IHV
        case WDI_TASK_IHV:
#endif
#ifdef WDI_TASK_CSA
        case WDI_TASK_CSA:
#endif
            immIndMsgId = msgId;
            break;

        case WDI_TASK_DOT11_RESET:
            WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            devCtx->Connected      = FALSE;
            devCtx->LinkUp         = FALSE;
            devCtx->AssocIndicated = FALSE;
            brcm_eapol_rx_queue_clear(&devCtx->EapolRxHold);
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_DOT11_RESET,
                                            msgId, portId, wdiTxId, FALSE,
                                            devCtx->ConnectedBssid)) {
                kickWork = TRUE;
            } else {
                WlanTeardownTxFlowRingLocked(devCtx);
                immIndMsgId = msgId;
            }
            break;

        case WDI_TASK_SCAN:
        case WDI_TASK_P2P_DISCOVER: {
            if (devCtx->ScanTaskPending && devCtx->ActiveScanTxId != 0U) {
                staleScanTxId  = devCtx->ActiveScanTxId;
                staleScanPort  = devCtx->ActiveScanPortId;
                staleScanMsgId = (devCtx->ActiveScanMsgId != 0U)
                                     ? devCtx->ActiveScanMsgId
                                     : WDI_TASK_SCAN;
                devCtx->ScanTaskPending       = FALSE;
                devCtx->ActiveScanTxId        = 0U;
                devCtx->ScanIoctlTransId      = 0U;
                devCtx->ScanTaskDeadlineTicks = 0ULL;
            }
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                (void)brcm_wdi_parse_scan_req(tlvBuf, tlvLen, &slot->u.Scan);
                if (devCtx->Connected) {
                    brcm_scan_apply_connected_limits(&slot->u.Scan);
                }
                slot->Kind          = APPLE_WLAN_WORK_SCAN;
                slot->MsgId         = msgId;
                slot->PortId        = portId;
                slot->TransactionId = wdiTxId;
                devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                devCtx->WorkQueueCount++;
                kickWork = TRUE;

                devCtx->ActiveScanTxId        = wdiTxId;
                devCtx->ActiveScanPortId      = portId;
                devCtx->ActiveScanMsgId       = msgId;
                devCtx->ScanIoctlTransId      = 0U;
                devCtx->ScanTaskDeadlineTicks = KeQueryInterruptTime() +
                                                ((ULONGLONG)APPLE_WLAN_WDI_SCAN_DEADLINE_MS * 10000ULL);
                devCtx->ScanTaskPending       = TRUE;
                startWatchdog                 = TRUE;
            }
            break;
        }

        case WDI_TASK_CONNECT:
#ifdef WDI_TASK_ROAM
        case WDI_TASK_ROAM:
#endif
        {
            BOOLEAN isRoamTask = FALSE;
#ifdef WDI_TASK_ROAM
            if (msgId == WDI_TASK_ROAM) {
                isRoamTask = TRUE;
            }
#endif
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                brcm_connect_params_t *conn = &slot->u.Connect;
                brcm_status_t pst = brcm_wdi_parse_connect_req(tlvBuf, tlvLen, conn);
                if (pst != BRCM_OK && isRoamTask && devCtx->TargetSsidLen > 0U &&
                    devCtx->TargetSsidLen <= BRCM_MSGBUF_MAX_SSID_LEN) {
                    /* WDI_TASK_ROAM may omit SSID TLV when roaming within current ESS */
                    RtlCopyMemory(conn->ssid, devCtx->TargetSsid, devCtx->TargetSsidLen);
                    conn->ssid_len = devCtx->TargetSsidLen;
                    conn->is_roam  = true;
                    pst            = BRCM_OK;
                }
                if (pst != BRCM_OK) {
                    wdiStatus = NDIS_STATUS_INVALID_DATA;
                } else {
                    if (devCtx->ConnectTaskPending && devCtx->ActiveConnectTxId != 0U) {
                        staleConnTxId = devCtx->ActiveConnectTxId;
                        staleConnPort = devCtx->ActiveConnectPortId;
                        devCtx->ConnectTaskPending       = FALSE;
                        devCtx->ActiveConnectTxId        = 0U;
                        devCtx->ConnectIoctlTransId      = 0U;
                        devCtx->ConnectTaskDeadlineTicks = 0ULL;
                    }

                    conn->ifidx = 0U;
                    if (conn->has_bssid && !WlanDiagIsValidUnicastMac(conn->bssid)) {
                        RtlZeroMemory(conn->bssid, sizeof(conn->bssid));
                        conn->has_bssid = false;
                    }
                    RtlZeroMemory(devCtx->ConnectedBssid, sizeof(devCtx->ConnectedBssid));
                    devCtx->ConnectedChannel  = (UINT8)(conn->chanspec & 0xFFU);
                    devCtx->ConnectedBand     = conn->band;
                    devCtx->ConnectedChanspec = conn->chanspec;
                    devCtx->ConnectedRssi     = 0;

                    /* Enrich BSSID / chanspec / band from scanned BSS cache when WDI omits them */
                    const brcm_bss_entry_t *cachedBss = WlanFindCachedBssLocked(
                        devCtx,
                        conn->has_bssid ? conn->bssid : NULL,
                        conn->ssid,
                        conn->ssid_len);
                    if (cachedBss != NULL) {
                        if (!conn->has_bssid) {
                            RtlCopyMemory(conn->bssid, cachedBss->bssid, 6U);
                            conn->has_bssid = true;
                        }
                        if (conn->chanspec == 0U && cachedBss->chanspec != 0U) {
                            conn->chanspec = cachedBss->chanspec;
                            devCtx->ConnectedChanspec = cachedBss->chanspec;
                        }
                        if (cachedBss->channel != 0U) {
                            devCtx->ConnectedChannel = cachedBss->channel;
                        }
                        if (cachedBss->band != 0U) {
                            conn->band            = cachedBss->band;
                            devCtx->ConnectedBand = cachedBss->band;
                        }
                        devCtx->ConnectedRssi = cachedBss->rssi;
                    }
                    if (conn->has_bssid) {
                        RtlCopyMemory(devCtx->ConnectedBssid, conn->bssid, 6U);
                    }

                    devCtx->Connected      = FALSE;
                    devCtx->LinkUp         = FALSE;
                    devCtx->AssocFailed    = FALSE;
                    devCtx->AssocIndicated = FALSE;
                    devCtx->AssocReqIesLen  = 0U;
                    devCtx->AssocRespIesLen = 0U;
                    devCtx->HaveAssocInfo   = FALSE;
                    brcm_eapol_rx_queue_clear(&devCtx->EapolRxHold);
                    devCtx->AssocStatus   = 0U;
                    devCtx->TargetSsidLen = conn->ssid_len;
                    RtlZeroMemory(devCtx->TargetSsid, sizeof(devCtx->TargetSsid));
                    if (conn->ssid_len > 0U && conn->ssid_len <= BRCM_MSGBUF_MAX_SSID_LEN) {
                        RtlCopyMemory(devCtx->TargetSsid, conn->ssid, conn->ssid_len);
                    }
                    /* Preserve exact WDI auth & cipher algorithms (WPA3-SAE, WPA3-Ent,
                     * WPA3-Ent-192, OWE, GCMP, GCMP-256, CCMP-256) without lossy collapse. */
                    if (conn->wdi_auth_algo != 0U) {
                        devCtx->TargetAuthAlgo = conn->wdi_auth_algo;
                    } else if (conn->wpa_auth == BRCM_WPA_AUTH_SAE) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_WPA3_SAE;
                    } else if (conn->wpa_auth == BRCM_WPA_AUTH_OWE) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_OWE;
                    } else if (conn->wpa_auth == BRCM_WPA_AUTH_WPA3_ENT_192) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_WPA3_ENT_192;
                    } else if ((conn->wpa_auth & BRCM_WPA_AUTH_WPA2_1X_SHA256) != 0U) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_WPA3_ENT;
                    } else if (conn->wpa_auth == BRCM_WPA_AUTH_WPA_PSK) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_WPA_PSK;
                    } else if (conn->wpa_auth == BRCM_WPA_AUTH_WPA2_UNSPECIFIED) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_RSNA;
                    } else if (conn->auth_type != 0U || conn->wpa_auth != BRCM_WPA_AUTH_DISABLED) {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_RSNA_PSK;
                    } else {
                        devCtx->TargetAuthAlgo = BRCM_WDI_AUTH_OPEN;
                    }
                    if (conn->wdi_cipher_algo != BRCM_WDI_CIPHER_NONE) {
                        devCtx->TargetCipherAlgo = conn->wdi_cipher_algo;
                    } else if (conn->wsec == BRCM_WSEC_TKIP) {
                        devCtx->TargetCipherAlgo = BRCM_WDI_CIPHER_TKIP;
                    } else if (conn->wsec != BRCM_WSEC_NONE) {
                        devCtx->TargetCipherAlgo = BRCM_WDI_CIPHER_CCMP;
                    } else {
                        devCtx->TargetCipherAlgo = BRCM_WDI_CIPHER_NONE;
                    }

                    slot->Kind          = isRoamTask ? APPLE_WLAN_WORK_ROAM : APPLE_WLAN_WORK_CONNECT;
                    slot->MsgId         = msgId;
                    slot->PortId        = portId;
                    slot->TransactionId = wdiTxId;
                    devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                    devCtx->WorkQueueCount++;
                    kickWork = TRUE;

                    devCtx->ActiveConnectTxId        = wdiTxId;
                    devCtx->ActiveConnectPortId      = portId;
                    devCtx->ActiveConnectMsgId       = msgId;
                    devCtx->ConnectIoctlTransId      = 0U;
                    devCtx->ConnectTaskDeadlineTicks = KeQueryInterruptTime() +
                                                       ((ULONGLONG)APPLE_WLAN_WDI_CONN_DEADLINE_MS * 10000ULL);
                    devCtx->ConnectTaskPending       = TRUE;
                    startWatchdog                    = TRUE;
                }
            }
            break;
        }

        case WDI_TASK_DISCONNECT:
            WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            devCtx->Connected      = FALSE;
            devCtx->LinkUp         = FALSE;
            devCtx->AssocIndicated = FALSE;
            brcm_eapol_rx_queue_clear(&devCtx->EapolRxHold);
            devCtx->ActiveDisconnectTxId   = wdiTxId;
            devCtx->ActiveDisconnectPortId = portId;
            devCtx->DisconnectTaskPending  = TRUE;
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_DISCONNECT,
                                            msgId, portId, wdiTxId, FALSE,
                                            devCtx->ConnectedBssid)) {
                kickWork = TRUE;
            } else {
                WlanTeardownTxFlowRingLocked(devCtx);
                devCtx->PendingWdiIndFlags |= APPLE_WLAN_IND_DISCONNECT_COMPLETE;
            }
            break;

        case WDI_SET_ADD_CIPHER_KEYS:
        case WDI_SET_DELETE_CIPHER_KEYS: {
            BOOLEAN isDelete = (msgId == WDI_SET_DELETE_CIPHER_KEYS) ? TRUE : FALSE;
            if (devCtx->WorkQueueCount >= APPLE_WLAN_WORK_QUEUE_DEPTH) {
                wdiStatus = NDIS_STATUS_RESOURCES;
            } else {
                PAPPLE_WLAN_WORK_ENTRY slot = &devCtx->WorkQueue[devCtx->WorkQueueTail];
                RtlZeroMemory(slot, sizeof(*slot));
                size_t keyCount = 0U;
                brcm_status_t kst = brcm_wdi_parse_cipher_keys_req(tlvBuf,
                                                                   tlvLen,
                                                                   isDelete ? true : false,
                                                                   slot->u.Keys,
                                                                   APPLE_WLAN_MAX_WDI_KEYS,
                                                                   &keyCount);
                if (kst != BRCM_OK) {
                    wdiStatus = isDelete ? NDIS_STATUS_SUCCESS : NDIS_STATUS_INVALID_DATA;
                } else if (keyCount > 0U) {
                    /* Defer M3 WifiRequestComplete until WdiWorkItem confirms all FW wsec_key IOCTLs */
                    slot->Kind          = isDelete
                                              ? APPLE_WLAN_WORK_DELETE_CIPHER_KEYS
                                              : APPLE_WLAN_WORK_ADD_CIPHER_KEYS;
                    slot->MsgId         = msgId;
                    slot->PortId        = portId;
                    slot->TransactionId = wdiTxId;
                    slot->HeldRequest   = SendRequest;
                    slot->KeyCount      = keyCount;
                    devCtx->WorkQueueTail = (devCtx->WorkQueueTail + 1U) % APPLE_WLAN_WORK_QUEUE_DEPTH;
                    devCtx->WorkQueueCount++;
                    kickWork             = TRUE;
                    deferRequestComplete = TRUE;
                }
            }
            break;
        }

        case WDI_TASK_SET_RADIO_STATE: {
            bool radioOn = true;
            (void)brcm_wdi_parse_radio_state_req(tlvBuf, tlvLen, &radioOn);
            if (!radioOn) {
                WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
                devCtx->Connected      = FALSE;
                devCtx->LinkUp         = FALSE;
                devCtx->AssocIndicated = FALSE;
                brcm_eapol_rx_queue_clear(&devCtx->EapolRxHold);
            }
            if (WlanEnqueueSimpleWorkLocked(devCtx, APPLE_WLAN_WORK_SET_RADIO_STATE,
                                            msgId, portId, wdiTxId,
                                            radioOn ? TRUE : FALSE, NULL)) {
                kickWork = TRUE;
            } else {
                wdiStatus = NDIS_STATUS_RESOURCES;
            }
            break;
        }

        default:
            break;
        }
    } else {
        /* Firmware not loaded yet: complete M4 tasks cleanly so WiFiCx does not hang */
        switch (msgId) {
#if defined(WDI_SET_POWER_STATE) || defined(WDI_ABORT_TASK)
#ifdef WDI_SET_POWER_STATE
        case WDI_SET_POWER_STATE:
#endif
#ifdef WDI_ABORT_TASK
        case WDI_ABORT_TASK:
#endif
            WlanAbortPendingWdiTasksLocked(devCtx, NDIS_STATUS_REQUEST_ABORTED);
            break;
#endif

        case WDI_TASK_OPEN:
        case WDI_TASK_CLOSE:
        case WDI_TASK_DOT11_RESET:
        case WDI_TASK_SCAN:
        case WDI_TASK_P2P_DISCOVER:
        case WDI_TASK_DISCONNECT:
#ifdef WDI_TASK_CREATE_PORT
        case WDI_TASK_CREATE_PORT:
#endif
#ifdef WDI_TASK_DELETE_PORT
        case WDI_TASK_DELETE_PORT:
#endif
#ifdef WDI_TASK_CHANGE_OPERATION_MODE
        case WDI_TASK_CHANGE_OPERATION_MODE:
#endif
#ifdef WDI_TASK_START_AP
        case WDI_TASK_START_AP:
#endif
#ifdef WDI_TASK_STOP_AP
        case WDI_TASK_STOP_AP:
#endif
#ifdef WDI_TASK_ROAM
        case WDI_TASK_ROAM:
#endif
#ifdef WDI_TASK_DELETE_PEER_STATE
        case WDI_TASK_DELETE_PEER_STATE:
#endif
#ifdef WDI_TASK_SET_POWER_DX
        case WDI_TASK_SET_POWER_DX:
#endif
#ifdef WDI_TASK_SET_POWER_D0
        case WDI_TASK_SET_POWER_D0:
#endif
#ifdef WDI_TASK_ABORT_SCAN
        case WDI_TASK_ABORT_SCAN:
#endif
#ifdef WDI_TASK_P2P_LISTEN
        case WDI_TASK_P2P_LISTEN:
#endif
#ifdef WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME
        case WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME:
#endif
#ifdef WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME
        case WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME:
#endif
#ifdef WDI_TASK_SEND_REQUEST_ACTION_FRAME
        case WDI_TASK_SEND_REQUEST_ACTION_FRAME:
#endif
#ifdef WDI_TASK_SEND_RESPONSE_ACTION_FRAME
        case WDI_TASK_SEND_RESPONSE_ACTION_FRAME:
#endif
#ifdef WDI_TASK_PNO
        case WDI_TASK_PNO:
#endif
#ifdef WDI_TASK_START_PNO
        case WDI_TASK_START_PNO:
#endif
#ifdef WDI_TASK_STOP_PNO
        case WDI_TASK_STOP_PNO:
#endif
#ifdef WDI_TASK_UPDATE_CONNECTION_STATE
        case WDI_TASK_UPDATE_CONNECTION_STATE:
#endif
#ifdef WDI_TASK_SET_ADAPTER_CAPABILITIES
        case WDI_TASK_SET_ADAPTER_CAPABILITIES:
#endif
#ifdef WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE
        case WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE:
#endif
#ifdef WDI_TASK_SEND_COMPLETE_INDICATION
        case WDI_TASK_SEND_COMPLETE_INDICATION:
#endif
#ifdef WDI_TASK_IHV
        case WDI_TASK_IHV:
#endif
#ifdef WDI_TASK_CSA
        case WDI_TASK_CSA:
#endif
            immIndMsgId = msgId;
            break;
        case WDI_TASK_CONNECT:
            wdiStatus = NDIS_STATUS_ADAPTER_NOT_READY;
            break;
        case WDI_TASK_SET_RADIO_STATE:
            radioStateSnap  = FALSE;
            emitRadioStatus = TRUE;
            immIndMsgId     = msgId;
            break;
        default:
            break;
        }
    }
    WdfSpinLockRelease(devCtx->HwLock);

    if (!deferRequestComplete) {
        wdiHdr->Status = wdiStatus;
        bytesWritten = sizeof(WDI_MESSAGE_HEADER);
        WifiRequestComplete(SendRequest, STATUS_SUCCESS, bytesWritten);
    }

    /* Emit M4 abort for any superseded scan/connect transaction ID */
    if (staleScanTxId != 0U) {
        WlanSendWdiIndication(devCtx,
                              staleScanMsgId,
                              staleScanPort,
                              staleScanTxId,
                              NDIS_STATUS_REQUEST_ABORTED,
                              NULL,
                              0U);
    }
    if (staleConnTxId != 0U) {
        WlanSendWdiIndication(devCtx,
                              WDI_TASK_CONNECT,
                              staleConnPort,
                              staleConnTxId,
                              NDIS_STATUS_REQUEST_ABORTED,
                              NULL,
                              0U);
    }

    /* Emit immediate M4 task completions & unsolicited radio status after M3 completes */
    if (!deferRequestComplete && wdiStatus == NDIS_STATUS_SUCCESS) {
        if (emitRadioStatus) {
            uint8_t rbuf[16];
            size_t rlen = 0U;
            if (brcm_wdi_build_radio_status(devCtx->FwReady ? true : false,
                                            radioStateSnap ? true : false,
                                            rbuf,
                                            sizeof(rbuf),
                                            &rlen) == BRCM_OK) {
                WlanSendWdiIndication(devCtx,
                                      WDI_INDICATION_RADIO_STATUS,
                                      portId,
                                      0U,
                                      NDIS_STATUS_SUCCESS,
                                      rbuf,
                                      (SIZE_T)rlen);
            }
        }
        if (immIndMsgId != 0U) {
            WlanSendWdiIndication(devCtx,
                                  immIndMsgId,
                                  portId,
                                  wdiTxId,
                                  NDIS_STATUS_SUCCESS,
                                  NULL,
                                  0U);
        }
    }

    WlanFlushPendingWdiIndications(devCtx);

    if (kickWork && devCtx->WdiWorkItem != WDF_NO_HANDLE && !devCtx->DeviceQuiesced) {
        WdfWorkItemEnqueue(devCtx->WdiWorkItem);
    }

    /* Arm bounded watchdog timer outside HwLock for async SCAN / CONNECT tasks */
    if (startWatchdog && !devCtx->DeviceQuiesced && devCtx->TaskWatchdogTimer != WDF_NO_HANDLE) {
        ULONG initialMs = (msgId == WDI_TASK_CONNECT)
                              ? APPLE_WLAN_CONNECT_POLL_MS
                              : APPLE_WLAN_TASK_POLL_MS;
        (void)WdfTimerStart(devCtx->TaskWatchdogTimer,
                            WDF_REL_TIMEOUT_IN_MS(initialMs));
    }
}

/* ==========================================================================
 * WiFiCx Adapter & NetAdapterCx TX/RX Ring Queues
 * ========================================================================== */

_Use_decl_annotations_
NTSTATUS AppleWlanEvtWificxCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *AdapterInit)
{
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(Device);

    NET_ADAPTER_DATAPATH_CALLBACKS dpCallbacks;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dpCallbacks,
                                        AppleWlanEvtCreateTxQueue,
                                        AppleWlanEvtCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(AdapterInit, &dpCallbacks);

    WDF_OBJECT_ATTRIBUTES adapterAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adapterAttrs, APPLE_WLAN_ADAPTER_CONTEXT);

    /* Register WiFiCx Peer-Address TX Demux (1 STA peer + 1 broadcast/multicast queue = 2 queues) */
    WIFI_ADAPTER_TX_DEMUX peerDemux;
    WIFI_ADAPTER_TX_PEER_ADDRESS_DEMUX_INIT(&peerDemux, 1U);
    WifiAdapterInitAddTxDemux(AdapterInit, &peerDemux);

    NETADAPTER netAdapter = WDF_NO_HANDLE;
    NTSTATUS status = NetAdapterCreate(AdapterInit, &adapterAttrs, &netAdapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WifiAdapterInitialize(netAdapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PAPPLE_WLAN_ADAPTER_CONTEXT adapterCtx = AppleWlanGetAdapterContext(netAdapter);
    adapterCtx->WdfDevice  = Device;
    adapterCtx->NetAdapter = netAdapter;
    devCtx->NetAdapter     = netAdapter;

    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCaps;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCaps,
                                             APPLE_WLAN_WIFI6E_MAX_BPS,
                                             APPLE_WLAN_WIFI6E_MAX_BPS);
    NetAdapterSetLinkLayerCapabilities(netAdapter, &linkCaps);
    NetAdapterSetLinkLayerMtuSize(netAdapter, 1500U);

    UCHAR macBytes[6];
    if (WlanDiagHasNonZeroMac(devCtx->MacAddress)) {
        RtlCopyMemory(macBytes, devCtx->MacAddress, sizeof(macBytes));
    } else {
        /* Deterministic locally-administered unicast fallback MAC if FW not yet up */
        macBytes[0] = 0x02U;
        macBytes[1] = 0xA4U;
        macBytes[2] = 0x83U;
        macBytes[3] = 0x43U;
        macBytes[4] = (UCHAR)(devCtx->BrcmDev.chip_id & 0xFFU);
        macBytes[5] = 0x01U;
    }
    NET_ADAPTER_LINK_LAYER_ADDRESS linkAddr;
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&linkAddr, sizeof(macBytes), macBytes);
    NetAdapterSetPermanentLinkLayerAddress(netAdapter, &linkAddr);
    NetAdapterSetCurrentLinkLayerAddress(netAdapter, &linkAddr);

    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 2);
    txCaps.FragmentRingNumberOfElementsHint = 512;

    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, 2048, 1);
    rxCaps.FragmentRingNumberOfElementsHint = 512;

    NetAdapterSetDataPathCapabilities(netAdapter, &txCaps, &rxCaps);

    /* Mandatory NetAdapterCx receive-filter capabilities: without this declaration,
     * NDIS never establishes OID_GEN_CURRENT_PACKET_FILTER and NetAdapterCx drops
     * 100% of delivered RX frames (EAPOL M1, DHCP Offer, ARP) before NDIS! */
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES rxFilterCaps;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&rxFilterCaps, AppleWlanEvtSetReceiveFilter);
    rxFilterCaps.SupportedPacketFilters =
        NetPacketFilterFlagDirected |
        NetPacketFilterFlagMulticast |
        NetPacketFilterFlagAllMulticast |
        NetPacketFilterFlagBroadcast |
        NetPacketFilterFlagPromiscuous;
    rxFilterCaps.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(netAdapter, &rxFilterCaps);

    status = NetAdapterStart(netAdapter);
    if (NT_SUCCESS(status)) {
        devCtx->AdapterStarted = TRUE;
        WlanPublishDiagRegistry(devCtx);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtWificxCreateP2pDevice(
    WDFDEVICE Device,
    WIFIDIRECT_DEVICE_INIT *WifiDirectDeviceInit)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(WifiDirectDeviceInit);
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
VOID AppleWlanEvtSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER ReceiveFilter)
{
    PAPPLE_WLAN_ADAPTER_CONTEXT adapterCtx = AppleWlanGetAdapterContext(Adapter);
    if (adapterCtx == NULL || adapterCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(adapterCtx->WdfDevice);
    if (devCtx != NULL) {
        NET_PACKET_FILTER_FLAGS filter = NetReceiveFilterGetPacketFilter(ReceiveFilter);
        (void)InterlockedExchange(&devCtx->PacketFilter, (LONG)filter);
    }
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT *TxQueueInit)
{
    PAPPLE_WLAN_ADAPTER_CONTEXT adapterCtx = AppleWlanGetAdapterContext(Adapter);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(adapterCtx->WdfDevice);

    NET_PACKET_QUEUE_CONFIG qCfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&qCfg,
                                 AppleWlanEvtTxQueueAdvance,
                                 AppleWlanEvtQueueSetNotification,
                                 AppleWlanEvtQueueCancel);
    qCfg.EvtStart = AppleWlanEvtQueueStart;

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, APPLE_WLAN_QUEUE_CONTEXT);

    NETPACKETQUEUE queue = WDF_NO_HANDLE;
    NTSTATUS status = NetTxQueueCreate(TxQueueInit, &qAttrs, &qCfg, &queue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(queue);
    qCtx->WdfDevice           = adapterCtx->WdfDevice;
    qCtx->Queue               = queue;
    qCtx->IsTx                = TRUE;
    qCtx->NotificationEnabled = TRUE;
    qCtx->NextPktId           = APPLE_WLAN_TX_POOL_COUNT + 1U;
    qCtx->ReadyToComplete     = 0U;

    NET_EXTENSION_QUERY extQuery;
    NET_EXTENSION_QUERY_INIT(&extQuery,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                             NetExtensionTypeFragment);
    NetTxQueueGetExtension(queue, &extQuery, &qCtx->VirtualAddressExtension);

    WdfSpinLockAcquire(devCtx->HwLock);
    for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
        if (devCtx->TxQueues[i] == WDF_NO_HANDLE) {
            devCtx->TxQueues[i] = queue;
            break;
        }
    }
    WdfSpinLockRelease(devCtx->HwLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT *RxQueueInit)
{
    PAPPLE_WLAN_ADAPTER_CONTEXT adapterCtx = AppleWlanGetAdapterContext(Adapter);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(adapterCtx->WdfDevice);

    NET_PACKET_QUEUE_CONFIG qCfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&qCfg,
                                 AppleWlanEvtRxQueueAdvance,
                                 AppleWlanEvtQueueSetNotification,
                                 AppleWlanEvtQueueCancel);
    qCfg.EvtStart = AppleWlanEvtQueueStart;

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qAttrs, APPLE_WLAN_QUEUE_CONTEXT);
    /* Clear devCtx->RxQueue ONLY on real queue object teardown (NOT on EvtPacketQueueCancel:
     * NetAdapterCx cancels & restarts the same RX queue during NDIS pause/restart around
     * connect/NLA, and a NULL handle made the poll timer's diag pump swallow DHCP/EAPOL). */
    qAttrs.EvtCleanupCallback = AppleWlanEvtRxQueueCleanup;

    NETPACKETQUEUE queue = WDF_NO_HANDLE;
    NTSTATUS status = NetRxQueueCreate(RxQueueInit, &qAttrs, &qCfg, &queue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(queue);
    qCtx->WdfDevice           = adapterCtx->WdfDevice;
    qCtx->Queue               = queue;
    qCtx->IsTx                = FALSE;
    qCtx->NotificationEnabled = TRUE;
    qCtx->NextPktId           = 1U;

    NET_EXTENSION_QUERY extQuery;
    NET_EXTENSION_QUERY_INIT(&extQuery,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                             NetExtensionTypeFragment);
    NetRxQueueGetExtension(queue, &extQuery, &qCtx->VirtualAddressExtension);

    WdfSpinLockAcquire(devCtx->HwLock);
    devCtx->RxQueue               = queue;
    devCtx->RxQueueCancelled      = FALSE;
    devCtx->RxNotificationEnabled = TRUE;
    WdfSpinLockRelease(devCtx->HwLock);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AppleWlanEvtRxQueueCleanup(WDFOBJECT Object)
{
    NETPACKETQUEUE queue = (NETPACKETQUEUE)Object;
    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(queue);
    if (qCtx == NULL || qCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(qCtx->WdfDevice);
    if (devCtx == NULL || devCtx->HwLock == WDF_NO_HANDLE) {
        return;
    }
    WdfSpinLockAcquire(devCtx->HwLock);
    if (devCtx->RxQueue == queue) {
        devCtx->RxQueue          = WDF_NO_HANDLE;
        devCtx->RxQueueCancelled = FALSE;
        if (!devCtx->RxNotificationEnabled) {
            if (devCtx->Interrupt != WDF_NO_HANDLE) {
                WdfInterruptAcquireLock(devCtx->Interrupt);
                devCtx->RxNotificationEnabled = TRUE;
                if (devCtx->FwReady && devCtx->MsgBuf.initialized &&
                    !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
                    brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
                }
                WdfInterruptReleaseLock(devCtx->Interrupt);
            } else {
                devCtx->RxNotificationEnabled = TRUE;
                if (devCtx->FwReady && devCtx->MsgBuf.initialized &&
                    !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
                    brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
                }
            }
        }
    }
    WdfSpinLockRelease(devCtx->HwLock);
}

static VOID WlanReapTxCompletionsLocked(_In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx)
{
    if (DevCtx == NULL || !DevCtx->FwReady || !DevCtx->MsgBuf.initialized) {
        return;
    }

    for (;;) {
        uint32_t count = 0U;
        brcm_status_t st = brcm_msgbuf_tx_reap_batch(&DevCtx->MsgBuf,
                                                     DevCtx->TxReapBatch,
                                                     APPLE_WLAN_REAP_BATCH_MAX,
                                                     &count);
        if (st != BRCM_OK || count == 0U) {
            break;
        }
        for (uint32_t c = 0U; c < count; c++) {
            const brcm_tx_completion_t *cmplt = &DevCtx->TxReapBatch[c];
            DevCtx->TxCompletedCount++;
            PAPPLE_WLAN_QUEUE_CONTEXT owner = NULL;
            if (cmplt->pktid >= 1U && cmplt->pktid <= APPLE_WLAN_TX_POOL_COUNT) {
                UINT32 slot = cmplt->pktid - 1U;
                owner = DevCtx->TxSlotOwner[slot];
                DevCtx->TxSlotBusy[slot]  = FALSE;
                DevCtx->TxSlotOwner[slot] = NULL;
            } else {
                for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
                    if (DevCtx->TxQueues[i] != WDF_NO_HANDLE) {
                        owner = AppleWlanGetQueueContext(DevCtx->TxQueues[i]);
                        break;
                    }
                }
            }
            if (owner != NULL) {
                owner->ReadyToComplete++;
            }
        }
        if (count < APPLE_WLAN_REAP_BATCH_MAX) {
            break;
        }
    }
}

_Use_decl_annotations_
VOID AppleWlanEvtTxQueueAdvance(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(PacketQueue);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(qCtx->WdfDevice);
    const NET_RING_COLLECTION *rings = NetTxQueueGetRingCollection(PacketQueue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);

    WdfSpinLockAcquire(devCtx->HwLock);

    /* Self-heal: re-register this TX queue if NetAdapterCx restarted it after Cancel */
    {
        BOOLEAN known = FALSE;
        for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
            if (devCtx->TxQueues[i] == PacketQueue) {
                known = TRUE;
                break;
            }
        }
        for (UINT32 i = 0U; !known && i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
            if (devCtx->TxQueues[i] == WDF_NO_HANDLE) {
                devCtx->TxQueues[i] = PacketQueue;
                known = TRUE;
            }
        }
    }

    /* 1. Reap completed TX descriptors first so bounce slots & per-queue credits free up */
    WlanReapTxCompletionsLocked(devCtx);

    if (!devCtx->FwReady || devCtx->DeviceQuiesced) {
        while (pr->NextIndex != pr->EndIndex) {
            NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pr->NextIndex);
            pkt->Ignore = 1;
            for (UINT32 fi = 0U; fi < pkt->FragmentCount && fr->NextIndex != fr->EndIndex; fi++) {
                fr->NextIndex = NetRingIncrementIndex(fr, fr->NextIndex);
            }
            pr->NextIndex = NetRingIncrementIndex(pr, pr->NextIndex);
        }
        while (pr->BeginIndex != pr->NextIndex) {
            NET_PACKET *donePkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
            donePkt->Ignore = 1;
            for (UINT32 fi = 0U; fi < donePkt->FragmentCount && fr->BeginIndex != fr->NextIndex; fi++) {
                fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
            }
            pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
        }
        qCtx->ReadyToComplete = 0U;
        WdfSpinLockRelease(devCtx->HwLock);
        return;
    }

    /* 2. Submit queued NetAdapterCx packets to active created Broadcom TX FlowRing */
    BOOLEAN flowReady = (devCtx->Connected && devCtx->ActiveTxFlowId != 0U &&
                         brcm_msgbuf_flowring_is_created(&devCtx->MsgBuf, devCtx->ActiveTxFlowId))
                            ? TRUE
                            : FALSE;
    UINT32 txSubmitted = 0U;
    while (pr->NextIndex != pr->EndIndex) {
        NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pr->NextIndex);
        if (pkt->Ignore || pkt->FragmentCount == 0U) {
            qCtx->ReadyToComplete++;
        } else if (!devCtx->Connected) {
            /* Not associated: drop cleanly so NetAdapterCx rings never stall */
            pkt->Ignore = 1;
            qCtx->ReadyToComplete++;
        } else if (!flowReady) {
            /* Associated and FlowRing creation is completing in PASSIVE_LEVEL WdiWorkItem:
             * hold packets in ring until FLOW_RING_CREATE_C (0x04) wakes TX queues. */
            break;
        } else {
            /* Validate fragments & extract leading <= 44B prefix for Native-802.11 -> Ethernet-II
             * conversion (WiFiCx hands NdisMediumNative802_11 TX frames; BCM4387 expects Ethernet-II). */
            UCHAR prefix[BRCM_MSGBUF_TX_PREFIX_LEN];
            SIZE_T prefixLen = 0U;
            SIZE_T totalLen = 0U;
            BOOLEAN fragsValid = TRUE;
            UINT32 scanIdx = pkt->FragmentIndex;
            for (UINT32 fi = 0U; fi < pkt->FragmentCount; fi++) {
                NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fr, scanIdx);
                NET_FRAGMENT_VIRTUAL_ADDRESS *fVa =
                    NetExtensionGetFragmentVirtualAddress(&qCtx->VirtualAddressExtension, scanIdx);
                if (f == NULL || fVa == NULL || fVa->VirtualAddress == NULL ||
                    f->Offset > f->Capacity ||
                    f->ValidLength > (f->Capacity - f->Offset) ||
                    f->ValidLength > (UINT64)(UINT16_MAX - totalLen)) {
                    fragsValid = FALSE;
                    break;
                }
                SIZE_T fragLen = (SIZE_T)f->ValidLength;
                if (prefixLen < sizeof(prefix) && fragLen > 0U) {
                    SIZE_T take = sizeof(prefix) - prefixLen;
                    if (fragLen < take) {
                        take = fragLen;
                    }
                    RtlCopyMemory(prefix + prefixLen,
                                  (const UCHAR *)fVa->VirtualAddress + f->Offset,
                                  take);
                    prefixLen += take;
                }
                totalLen += fragLen;
                scanIdx = NetRingIncrementIndex(fr, scanIdx);
            }

            brcm_tx_frame_plan_t plan;
            RtlZeroMemory(&plan, sizeof(plan));
            brcm_status_t planSt = fragsValid
                                       ? brcm_msgbuf_plan_tx_frame(prefix, prefixLen, totalLen, &plan)
                                       : BRCM_ERR_INVALID_ARG;
            if (planSt != BRCM_OK ||
                plan.kind == BRCM_TX_FRAME_INVALID_NATIVE_WIFI ||
                plan.ethernet_length < BRCM_MSGBUF_ETH_HDR_LEN ||
                plan.ethernet_length > APPLE_WLAN_TX_BUF_BYTES ||
                devCtx->TxSlabVa == NULL ||
                devCtx->TxSlabIova == 0ULL) {
                /* Drop malformed / oversized / unmappable frames cleanly without stalling rings.
                 * STRICT T8110 DART SAFETY: NEVER pass raw OS fragLa->LogicalAddress to TX_POST! */
                pkt->Ignore = 1;
                qCtx->ReadyToComplete++;
                devCtx->TxDroppedCount++;
            } else {
                UINT32 bounceSlot = APPLE_WLAN_TX_POOL_COUNT;
                for (UINT32 probe = 0U; probe < APPLE_WLAN_TX_POOL_COUNT; probe++) {
                    UINT32 cand = (devCtx->TxSlotCursor + probe) % APPLE_WLAN_TX_POOL_COUNT;
                    if (!devCtx->TxSlotBusy[cand]) {
                        bounceSlot = cand;
                        break;
                    }
                }
                if (bounceSlot >= APPLE_WLAN_TX_POOL_COUNT) {
                    /* All EL2 DART-mapped TxSlab slots in flight: wait for TX completions */
                    break;
                }

                PUCHAR dstSlot = devCtx->TxSlabVa + ((SIZE_T)bounceSlot * APPLE_WLAN_TX_BUF_BYTES);
                RtlCopyMemory(dstSlot, plan.ethernet_header, BRCM_MSGBUF_ETH_HDR_LEN);

                SIZE_T payloadOffset = plan.payload_offset;
                SIZE_T payloadCopied = 0U;
                SIZE_T payloadWant   = plan.ethernet_length - BRCM_MSGBUF_ETH_HDR_LEN;
                UINT32 copyIdx = pkt->FragmentIndex;
                for (UINT32 fi = 0U; fi < pkt->FragmentCount; fi++) {
                    NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fr, copyIdx);
                    NET_FRAGMENT_VIRTUAL_ADDRESS *fVa =
                        NetExtensionGetFragmentVirtualAddress(&qCtx->VirtualAddressExtension, copyIdx);
                    SIZE_T fragLen = (f != NULL) ? (SIZE_T)f->ValidLength : 0U;
                    if (payloadOffset >= fragLen) {
                        payloadOffset -= fragLen;
                    } else if (f != NULL && fVa != NULL && fVa->VirtualAddress != NULL) {
                        SIZE_T copyLen = fragLen - payloadOffset;
                        if (copyLen > (payloadWant - payloadCopied)) {
                            copyLen = payloadWant - payloadCopied;
                        }
                        if (copyLen > 0U) {
                            RtlCopyMemory(dstSlot + BRCM_MSGBUF_ETH_HDR_LEN + payloadCopied,
                                          (const UCHAR *)fVa->VirtualAddress + f->Offset + payloadOffset,
                                          copyLen);
                            payloadCopied += copyLen;
                        }
                        payloadOffset = 0U;
                    }
                    copyIdx = NetRingIncrementIndex(fr, copyIdx);
                }

                if (payloadOffset != 0U || payloadCopied != payloadWant) {
                    pkt->Ignore = 1;
                    qCtx->ReadyToComplete++;
                    devCtx->TxDroppedCount++;
                } else {
                    uint64_t dataIova = devCtx->TxSlabIova +
                                        ((UINT64)bounceSlot * APPLE_WLAN_TX_BUF_BYTES);
                    UINT32 pktId = bounceSlot + 1U;
                    brcm_status_t txSt = brcm_msgbuf_tx_submit_batch(&devCtx->MsgBuf,
                                                                     0U,
                                                                     pktId,
                                                                     devCtx->ActiveTxFlowId,
                                                                     dstSlot,
                                                                     dataIova,
                                                                     (uint16_t)plan.ethernet_length);
                    if (txSt == BRCM_ERR_RING_FULL) {
                        /* Stop advancing NextIndex so NetAdapterCx retries when TX completions drain */
                        break;
                    }
                    if (txSt == BRCM_OK) {
                        devCtx->TxSlotBusy[bounceSlot]  = TRUE;
                        devCtx->TxSlotOwner[bounceSlot] = qCtx;
                        devCtx->TxSlotCursor = (bounceSlot + 1U) % APPLE_WLAN_TX_POOL_COUNT;
                        txSubmitted++;
                        devCtx->TxSubmittedCount++;
                        if (plan.kind == BRCM_TX_FRAME_NATIVE_WIFI) {
                            devCtx->TxNative80211Count++;
                        }
                        WlanTrackEapolTxLocked(devCtx, dstSlot, plan.ethernet_length);
                    } else {
                        pkt->Ignore = 1;
                        qCtx->ReadyToComplete++;
                        devCtx->TxDroppedCount++;
                    }
                }
            }
        }
        for (UINT32 fi = 0U; fi < pkt->FragmentCount && fr->NextIndex != fr->EndIndex; fi++) {
            fr->NextIndex = NetRingIncrementIndex(fr, fr->NextIndex);
        }
        pr->NextIndex = NetRingIncrementIndex(pr, pr->NextIndex);
    }
    if (txSubmitted > 0U) {
        (void)brcm_msgbuf_commit_tx(&devCtx->MsgBuf, devCtx->ActiveTxFlowId, true);
    }

    /* 3. Reap any fast completions and advance only THIS queue's BeginIndex */
    WlanReapTxCompletionsLocked(devCtx);
    while (qCtx->ReadyToComplete > 0U && pr->BeginIndex != pr->NextIndex) {
        NET_PACKET *donePkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        for (UINT32 fi = 0U; fi < donePkt->FragmentCount && fr->BeginIndex != fr->NextIndex; fi++) {
            fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
        }
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
        qCtx->ReadyToComplete--;
    }

    WdfSpinLockRelease(devCtx->HwLock);
}

static BOOLEAN WlanEmitNative80211RxPacketLocked(
    _In_ PAPPLE_WLAN_DEVICE_CONTEXT DevCtx,
    _In_ PAPPLE_WLAN_QUEUE_CONTEXT QueueCtx,
    _In_ NET_RING *PacketRing,
    _In_ NET_RING *FragmentRing,
    _Inout_ PUINT32 PktIdx,
    _Inout_ PUINT32 FragIdx,
    _In_reads_bytes_(EthLen) const uint8_t *EthPtr,
    _In_ SIZE_T EthLen)
{
    if (*PktIdx == PacketRing->EndIndex || *FragIdx == FragmentRing->EndIndex) {
        return FALSE;
    }
    NET_FRAGMENT *frag = NetRingGetFragmentAtIndex(FragmentRing, *FragIdx);
    NET_FRAGMENT_VIRTUAL_ADDRESS *fragVa =
        NetExtensionGetFragmentVirtualAddress(&QueueCtx->VirtualAddressExtension, *FragIdx);
    if (frag == NULL || fragVa == NULL || fragVa->VirtualAddress == NULL) {
        return FALSE;
    }

    /* Convert Broadcom FullMAC RX Ethernet-II into From-DS 802.11 Data +
     * RFC 1042 LLC/SNAP required by WiFiCx NdisMediumNative802_11! */
    uint16_t seq = (uint16_t)(DevCtx->RxDot11Seq & 0x0FFFU);
    DevCtx->RxDot11Seq = (UINT16)((DevCtx->RxDot11Seq + 1U) & 0x0FFFU);
    size_t nativeLen = 0U;
    brcm_status_t convSt = brcm_msgbuf_eth_to_dot11_rx(EthPtr,
                                                       EthLen,
                                                       DevCtx->ConnectedBssid,
                                                       seq,
                                                       (uint8_t *)fragVa->VirtualAddress,
                                                       (size_t)frag->Capacity,
                                                       &nativeLen);
    if (convSt != BRCM_OK || nativeLen > (size_t)frag->Capacity) {
        return FALSE;
    }

    frag->Offset      = 0U;
    frag->ValidLength = (UINT64)nativeLen;

    NET_PACKET *pkt = NetRingGetPacketAtIndex(PacketRing, *PktIdx);
    RtlZeroMemory(pkt, sizeof(*pkt));
    pkt->FragmentIndex             = *FragIdx;
    pkt->FragmentCount             = 1;
    pkt->Ignore                    = 0;
    pkt->Layout.Layer2Type         = NetPacketLayer2TypeIeee80211;
    pkt->Layout.Layer2HeaderLength = 0;

    DevCtx->RxDeliveredCount++;
    DevCtx->RxNative80211Count++;
    *FragIdx = NetRingIncrementIndex(FragmentRing, *FragIdx);
    *PktIdx  = NetRingIncrementIndex(PacketRing, *PktIdx);
    return TRUE;
}

_Use_decl_annotations_
VOID AppleWlanEvtRxQueueAdvance(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(PacketQueue);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(qCtx->WdfDevice);
    const NET_RING_COLLECTION *rings = NetRxQueueGetRingCollection(PacketQueue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);

    WdfSpinLockAcquire(devCtx->HwLock);
    /* Self-heal: NetAdapterCx restarted this queue after EvtPacketQueueCancel */
    devCtx->RxQueue          = PacketQueue;
    devCtx->RxQueueCancelled = FALSE;
    if (!devCtx->FwReady || devCtx->RxSlabVa == NULL) {
        WdfSpinLockRelease(devCtx->HwLock);
        return;
    }

    /* 0. Retry any previously deferred IOCTLRESP / EVENT_BUF / RXBUF reposts first! */
    UINT32 rxReposted = WlanRetryPendingRepostsLocked(devCtx, FALSE);
    BOOLEAN indicateBssList = FALSE;
    UINT32 pktIdx = pr->BeginIndex;
    UINT32 fragIdx = fr->BeginIndex;
    devCtx->RxAdvanceCalls++;
    if (pktIdx == pr->EndIndex || fragIdx == fr->EndIndex) {
        devCtx->RxNoRingSpace++;
    }

    /* 1. Once WDI_INDICATION_ASSOCIATION_RESULT + CONNECT M4 have completed, replay any
     *    early EAPOL M1 (0x888E) frames buffered during the association window first! */
    if (devCtx->AssocIndicated) {
        while (pktIdx != pr->EndIndex &&
               fragIdx != fr->EndIndex &&
               devCtx->EapolRxHold.count > 0U) {
            size_t heldLen = 0U;
            if (!brcm_eapol_rx_queue_pop(&devCtx->EapolRxHold,
                                         devCtx->EapolDrainBuf,
                                         sizeof(devCtx->EapolDrainBuf),
                                         &heldLen)) {
                break;
            }
            (void)WlanEmitNative80211RxPacketLocked(devCtx, qCtx, pr, fr,
                                                    &pktIdx, &fragIdx,
                                                    devCtx->EapolDrainBuf, heldLen);
        }
    }

    /* 2. Reap live D2H_RX_COMPLETE completions in batched bursts (single r_ptr commit/barrier) */
    while (pktIdx != pr->EndIndex && fragIdx != fr->EndIndex) {
        /* Cap batch to available NetAdapterCx packet/fragment ring descriptors */
        UINT32 pktAvail = (pr->EndIndex >= pktIdx)
                              ? (pr->EndIndex - pktIdx)
                              : (pr->NumberOfElements - pktIdx + pr->EndIndex);
        UINT32 fragAvail = (fr->EndIndex >= fragIdx)
                               ? (fr->EndIndex - fragIdx)
                               : (fr->NumberOfElements - fragIdx + fr->EndIndex);
        UINT32 budget = (pktAvail < fragAvail) ? pktAvail : fragAvail;
        if (budget == 0U) {
            break;
        }
        if (budget > APPLE_WLAN_REAP_BATCH_MAX) {
            budget = APPLE_WLAN_REAP_BATCH_MAX;
        }

        uint32_t reaped = 0U;
        brcm_status_t reapSt = brcm_msgbuf_rx_reap_batch(&devCtx->MsgBuf,
                                                         devCtx->RxReapBatch,
                                                         budget,
                                                         &reaped);
        if (reapSt != BRCM_OK || reaped == 0U) {
            break;
        }

        for (uint32_t bi = 0U; bi < reaped; bi++) {
            const brcm_rx_completion_t *rxc = &devCtx->RxReapBatch[bi];
            devCtx->RxReapedAdvance++;
            if (rxc->pktid < 1U || rxc->pktid > APPLE_WLAN_RX_POOL_COUNT) {
                devCtx->RxBadPktId++;
                continue;
            }

            /* Strictly validate firmware RX offset/len within the posted 2048-byte slot */
            BOOLEAN isWlEvent = FALSE;
            if (rxc->data_offset <= APPLE_WLAN_RX_BUF_BYTES &&
                rxc->data_len <= (APPLE_WLAN_RX_BUF_BYTES - rxc->data_offset)) {
                SIZE_T slabOff = ((SIZE_T)(rxc->pktid - 1U) * APPLE_WLAN_RX_BUF_BYTES) +
                                 (SIZE_T)rxc->data_offset;
                SIZE_T rawLen  = (SIZE_T)rxc->data_len;

                /* Intercept Broadcom 0x886C async WL event frames (ESCAN_RESULT, LINK, SET_SSID) */
                if (rawLen >= 72U &&
                    slabOff <= devCtx->RxSlabBytes &&
                    rawLen <= (devCtx->RxSlabBytes - slabOff)) {
                    BOOLEAN indNow = FALSE;
                    isWlEvent = WlanIngestWlEventLocked(devCtx,
                                                        devCtx->RxSlabVa + slabOff,
                                                        rawLen,
                                                        &indNow);
                    if (indNow) {
                        indicateBssList = TRUE;
                    }
                }

                if (!isWlEvent && rawLen >= BRCM_MSGBUF_ETH_HDR_LEN &&
                    slabOff <= devCtx->RxSlabBytes &&
                    rawLen <= (devCtx->RxSlabBytes - slabOff)) {
                    const uint8_t *rxPtr = devCtx->RxSlabVa + slabOff;
                    BOOLEAN isEapol = WlanTrackEapolRxLocked(devCtx, rxPtr, rawLen);
                    if (isEapol && !devCtx->AssocIndicated) {
                        /* Hold early EAPOL M1 until WDI_INDICATION_ASSOCIATION_RESULT + M4 finish */
                        if (brcm_eapol_rx_queue_push(&devCtx->EapolRxHold, rxPtr, rawLen)) {
                            devCtx->EapolRxBufferedPreAssoc++;
                        } else {
                            devCtx->EapolRxDroppedPreAssoc++;
                        }
                    } else if (devCtx->AssocIndicated) {
                        if (!WlanEmitNative80211RxPacketLocked(devCtx, qCtx, pr, fr,
                                                               &pktIdx, &fragIdx,
                                                               rxPtr, rawLen)) {
                            devCtx->RxEmitFail++;
                        }
                    } else {
                        devCtx->RxDroppedNoAssoc++;
                    }
                }
            }

            /* Repost buffer to firmware RX ring (batched w_ptr commit + doorbell;
             * track slot in RxRepostTracker if ring is temporarily full so it never leaks). */
            UINT32 slotIdx = rxc->pktid - 1U;
            UINT64 bufIova = devCtx->RxSlabIova + ((UINT64)slotIdx * APPLE_WLAN_RX_BUF_BYTES);
            if (brcm_msgbuf_post_rx_buf_batch(&devCtx->MsgBuf,
                                              rxc->pktid,
                                              bufIova,
                                              APPLE_WLAN_RX_BUF_BYTES) == BRCM_OK) {
                rxReposted++;
            } else {
                brcm_rx_repost_tracker_mark(&devCtx->RxRepostTracker, slotIdx);
            }
        }
        if (reaped < budget) {
            break;
        }
    }

    pr->NextIndex = pktIdx;
    fr->NextIndex = fragIdx;
    KeMemoryBarrier();
    pr->BeginIndex = pktIdx;
    fr->BeginIndex = fragIdx;

    if (rxReposted > 0U) {
        (void)brcm_msgbuf_commit_rx_post(&devCtx->MsgBuf, true);
    }

    WdfSpinLockRelease(devCtx->HwLock);

    if (indicateBssList) {
        WlanEmitBssEntryListIndication(devCtx);
    }
    WlanFlushPendingWdiIndications(devCtx);
}

_Use_decl_annotations_
VOID AppleWlanEvtQueueSetNotification(NETPACKETQUEUE PacketQueue, BOOLEAN NotificationEnabled)
{
    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(PacketQueue);
    if (qCtx == NULL || qCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(qCtx->WdfDevice);
    if (devCtx == NULL || devCtx->HwLock == WDF_NO_HANDLE) {
        return;
    }

    if (qCtx->IsTx) {
        BOOLEAN notifyTx = FALSE;
        WdfSpinLockAcquire(devCtx->HwLock);
        qCtx->NotificationEnabled = NotificationEnabled;
        if (NotificationEnabled && !devCtx->DeviceQuiesced && devCtx->FwReady &&
            (qCtx->ReadyToComplete > 0U ||
             brcm_msgbuf_ring_has_unread(&devCtx->MsgBuf, BRCM_RING_D2H_TX_COMPLETE))) {
            notifyTx = TRUE;
        }
        WdfSpinLockRelease(devCtx->HwLock);
        if (notifyTx) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(PacketQueue);
        }
        return;
    }

    /* True NAPI notification gating for RX queue:
     * - FALSE: mask MAILBOXMASK at DIRQL so hardware stops firing MSI while NetAdapterCx
     *          drains the RX burst in polling mode.
     * - TRUE:  re-enable MAILBOXMASK at DIRQL (generating an immediate rising-edge MSI if
     *          any D2H doorbell fired while masked) and notify immediately if unread frames
     *          or deferred EAPOL M1 packets are already queued. */
    BOOLEAN replayPending = FALSE;
    WdfSpinLockAcquire(devCtx->HwLock);
    qCtx->NotificationEnabled = NotificationEnabled;
    if (!NotificationEnabled) {
        if (devCtx->Interrupt != WDF_NO_HANDLE) {
            WdfInterruptAcquireLock(devCtx->Interrupt);
            devCtx->RxNotificationEnabled = FALSE;
            if (devCtx->FwReady && devCtx->MsgBuf.initialized) {
                brcm_msgbuf_irq_disable(&devCtx->MsgBuf);
            }
            WdfInterruptReleaseLock(devCtx->Interrupt);
        } else {
            devCtx->RxNotificationEnabled = FALSE;
            if (devCtx->FwReady && devCtx->MsgBuf.initialized) {
                brcm_msgbuf_irq_disable(&devCtx->MsgBuf);
            }
        }
    } else {
        devCtx->RxQueue          = PacketQueue;
        devCtx->RxQueueCancelled = FALSE;
        if (devCtx->Interrupt != WDF_NO_HANDLE) {
            WdfInterruptAcquireLock(devCtx->Interrupt);
            devCtx->RxNotificationEnabled = TRUE;
            if (devCtx->FwReady && devCtx->MsgBuf.initialized &&
                !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
                brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
            }
            WdfInterruptReleaseLock(devCtx->Interrupt);
        } else {
            devCtx->RxNotificationEnabled = TRUE;
            if (devCtx->FwReady && devCtx->MsgBuf.initialized &&
                !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
                brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
            }
        }
        if (!devCtx->DeviceQuiesced && devCtx->FwReady &&
            ((devCtx->AssocIndicated && devCtx->EapolRxHold.count > 0U) ||
             brcm_msgbuf_ring_has_unread(&devCtx->MsgBuf, BRCM_RING_D2H_RX_COMPLETE))) {
            replayPending = TRUE;
        }
    }
    WdfSpinLockRelease(devCtx->HwLock);

    if (replayPending) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(PacketQueue);
    }
}

_Use_decl_annotations_
VOID AppleWlanEvtQueueStart(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(PacketQueue);
    if (qCtx == NULL || qCtx->WdfDevice == WDF_NO_HANDLE) {
        return;
    }
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(qCtx->WdfDevice);
    if (devCtx == NULL || devCtx->HwLock == WDF_NO_HANDLE) {
        return;
    }
    WdfSpinLockAcquire(devCtx->HwLock);
    if (qCtx->IsTx) {
        BOOLEAN known = FALSE;
        for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
            if (devCtx->TxQueues[i] == PacketQueue) {
                known = TRUE;
                break;
            }
        }
        for (UINT32 i = 0U; !known && i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
            if (devCtx->TxQueues[i] == WDF_NO_HANDLE) {
                devCtx->TxQueues[i] = PacketQueue;
                known = TRUE;
            }
        }
    } else {
        /* NetAdapterCx started or restarted this RX queue (including after EvtPacketQueueCancel). */
        devCtx->RxQueue          = PacketQueue;
        devCtx->RxQueueCancelled = FALSE;
    }
    WdfSpinLockRelease(devCtx->HwLock);
}

_Use_decl_annotations_
VOID AppleWlanEvtQueueCancel(NETPACKETQUEUE PacketQueue)
{
    PAPPLE_WLAN_QUEUE_CONTEXT qCtx = AppleWlanGetQueueContext(PacketQueue);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(qCtx->WdfDevice);

    if (qCtx->IsTx) {
        const NET_RING_COLLECTION *rings = NetTxQueueGetRingCollection(PacketQueue);
        NET_RING *pr = NetRingCollectionGetPacketRing(rings);
        NET_RING *fr = NetRingCollectionGetFragmentRing(rings);
        while (pr->BeginIndex != pr->EndIndex) {
            NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
            pkt->Ignore = 1;
            pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
        }
        pr->NextIndex  = pr->EndIndex;
        fr->BeginIndex = fr->EndIndex;
        fr->NextIndex  = fr->EndIndex;
        if (devCtx != NULL) {
            WdfSpinLockAcquire(devCtx->HwLock);
            WlanReapTxCompletionsLocked(devCtx);
            for (UINT32 i = 0U; i < APPLE_WLAN_MAX_TX_QUEUES; i++) {
                if (devCtx->TxQueues[i] == PacketQueue) {
                    devCtx->TxQueues[i] = WDF_NO_HANDLE;
                }
            }
            /* Detach cancelled queue owner ONLY — NEVER clear TxSlotBusy[] while
             * hardware may still DMA-read in-flight TX bounce buffers! Slots will
             * be freed cleanly when D2H TX_STATUS or FLOW_RING_DELETE_C arrives. */
            for (UINT32 s = 0U; s < APPLE_WLAN_TX_POOL_COUNT; s++) {
                if (devCtx->TxSlotOwner[s] == qCtx) {
                    devCtx->TxSlotOwner[s] = NULL;
                }
            }
            qCtx->ReadyToComplete = 0U;
            WdfSpinLockRelease(devCtx->HwLock);
        }
    } else {
        const NET_RING_COLLECTION *rings = NetRxQueueGetRingCollection(PacketQueue);
        NET_RING *pr = NetRingCollectionGetPacketRing(rings);
        NET_RING *fr = NetRingCollectionGetFragmentRing(rings);
        while (fr->BeginIndex != fr->EndIndex) {
            fr->BeginIndex = NetRingIncrementIndex(fr, fr->BeginIndex);
        }
        fr->NextIndex = fr->EndIndex;
        while (pr->BeginIndex != pr->EndIndex) {
            NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
            pkt->FragmentCount = 0;
            pkt->Ignore        = 1;
            pr->BeginIndex     = NetRingIncrementIndex(pr, pr->BeginIndex);
        }
        pr->NextIndex = pr->EndIndex;
        if (devCtx != NULL && devCtx->HwLock != WDF_NO_HANDLE) {
            WdfSpinLockAcquire(devCtx->HwLock);
            if (devCtx->RxQueue == PacketQueue) {
                /* Keep the handle (queue may be restarted); stop notifying it and
                 * restore MAILBOXMASK so control IOCTLs/events are never left masked. */
                devCtx->RxQueueCancelled = TRUE;
                if (!devCtx->RxNotificationEnabled) {
                    if (devCtx->Interrupt != WDF_NO_HANDLE) {
                        WdfInterruptAcquireLock(devCtx->Interrupt);
                        devCtx->RxNotificationEnabled = TRUE;
                        if (devCtx->FwReady && devCtx->MsgBuf.initialized &&
                            !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
                            brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
                        }
                        WdfInterruptReleaseLock(devCtx->Interrupt);
                    } else {
                        devCtx->RxNotificationEnabled = TRUE;
                        if (devCtx->FwReady && devCtx->MsgBuf.initialized &&
                            !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
                            brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
                        }
                    }
                }
            }
            WdfSpinLockRelease(devCtx->HwLock);
        }
    }
}

/* ==========================================================================
 * MSI Interrupt Enable/Disable, ISR & DPC (Linux brcmfmac edge-rearm flow)
 * ========================================================================== */

_Use_decl_annotations_
static BOOLEAN AppleWlanEvtRearmMsiSync(
    WDFINTERRUPT Interrupt,
    WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Interrupt);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)Context;
    if (devCtx != NULL && devCtx->FwReady && devCtx->MsgBuf.initialized &&
        !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected &&
        devCtx->RxNotificationEnabled) {
        brcm_msgbuf_irq_enable(&devCtx->MsgBuf);
    }
    return TRUE;
}

_Use_decl_annotations_
static BOOLEAN AppleWlanEvtAckAndRearmMsiSync(
    WDFINTERRUPT Interrupt,
    WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Interrupt);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = (PAPPLE_WLAN_DEVICE_CONTEXT)Context;
    if (devCtx != NULL && devCtx->FwReady && devCtx->MsgBuf.initialized &&
        !devCtx->DeviceQuiesced && !devCtx->FwTrapDetected) {
        (void)brcm_msgbuf_ack_and_rearm_msi(&devCtx->MsgBuf);
    }
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtInterruptEnable(WDFINTERRUPT Interrupt, WDFDEVICE AssociatedDevice)
{
    UNREFERENCED_PARAMETER(Interrupt);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(AssociatedDevice);
    if (devCtx != NULL && devCtx->MsgBuf.initialized && !devCtx->DeviceQuiesced) {
        /* Runs at DIRQL right after IoConnectInterruptEx enables SPI 513 in GICD_ISENABLER:
         * clear any stale MAILBOXINT from PrepareHardware and toggle MAILBOXMASK 0 -> 0xFFFF
         * so the next D2H doorbell generates a clean rising edge MSI TLP. */
        (void)brcm_msgbuf_ack_and_rearm_msi(&devCtx->MsgBuf);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AppleWlanEvtInterruptDisable(WDFINTERRUPT Interrupt, WDFDEVICE AssociatedDevice)
{
    UNREFERENCED_PARAMETER(Interrupt);

    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(AssociatedDevice);
    if (devCtx != NULL && devCtx->MsgBuf.initialized) {
        brcm_msgbuf_irq_disable(&devCtx->MsgBuf);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AppleWlanEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);

    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(device);

    if (!devCtx->FwReady || !devCtx->MsgBuf.initialized) {
        if (devCtx->IsMessageSignaled) {
            (void)InterlockedIncrement(&devCtx->MsiCount);
            return TRUE;
        }
        return FALSE;
    }

    uint32_t msiMask = brcm_msgbuf_isr_ack_and_mask(&devCtx->MsgBuf);
    if (msiMask == 0U) {
        if (!devCtx->IsMessageSignaled) {
            return FALSE;
        }
        /* Dedicated edge-triggered MSI is positive ownership even if MAILBOXINT was
         * already cleared before the ISR read it: still count & wake DPC to drain rings. */
        msiMask = 0x80000000U;
    }

    (void)InterlockedIncrement(&devCtx->MsiCount);
    InterlockedOr((volatile LONG *)&devCtx->PendingMsiMask, (LONG)msiMask);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

_Use_decl_annotations_
VOID AppleWlanEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(AssociatedObject);

    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_WLAN_DEVICE_CONTEXT devCtx = AppleWlanGetDeviceContext(device);

    ULONG msiMask = (ULONG)InterlockedExchange((volatile LONG *)&devCtx->PendingMsiMask, 0);
    if (!devCtx->FwReady || devCtx->DeviceQuiesced) {
        return;
    }

    BOOLEAN fwTrapped = FALSE;

    if (msiMask != 0U) {
        /* Retry any deferred IOCTLRESP / EVENT_BUF / RXBUF reposts & drain control ring */
        NETPACKETQUEUE rxQ = WDF_NO_HANDLE;
        WdfSpinLockAcquire(devCtx->HwLock);
        (void)WlanRetryPendingRepostsLocked(devCtx, TRUE);
        WlanDrainControlCompletionsLocked(devCtx, 0U, NULL);
        rxQ = devCtx->RxQueue;
        /* Avoid 4 BAR2 MMIO reads on every data MSI: inspect firmware trap only when
         * the D2H mailbox/halt interrupt bit (FN0_0 / FN0_1) was asserted (slow 1.5 s
         * watchdog timer covers silent hangs). */
        if ((msiMask & BRCM_PCIE2_MB_INT_FN0) != 0U && WlanDetectFwTrapLocked(devCtx)) {
            fwTrapped = TRUE;
        } else if (rxQ == WDF_NO_HANDLE) {
            WlanDiagPumpRxLocked(devCtx);
        }
        if (devCtx->RxQueueCancelled) {
            rxQ = WDF_NO_HANDLE;
        }
        WdfSpinLockRelease(devCtx->HwLock);

        /* Emit any deferred WiFiCx async WDI indications outside HwLock */
        WlanFlushPendingWdiIndications(devCtx);

        if (fwTrapped) {
            /* Firmware trapped: kick PASSIVE_LEVEL auto-recovery and keep MSI masked! */
            WlanKickWorkItem(devCtx);
            return;
        }

        /* Wake NetAdapterCx TX and RX queues */
        WlanNotifyAllTxQueues(devCtx);
        if (rxQ != WDF_NO_HANDLE) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(rxQ);
        }
    }

    /* Re-enable MAILBOXMASK serialized at DIRQL ONLY if NAPI RX notifications remain enabled:
     * while NetAdapterCx has NotificationEnabled == FALSE, keep MAILBOXMASK masked. */
    (void)WdfInterruptSynchronize(Interrupt, AppleWlanEvtRearmMsiSync, devCtx);
}

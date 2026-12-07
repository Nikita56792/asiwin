/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Multi-Gen WDDM 3.x KMDOD & Multi-Engine Display/GPU Driver
 *
 * Features:
 *  - Per-SoC OPP power initdata & dynamic P-max boost governor (M1/M2/M4)
 *  - Zero-copy DirectFlip / ProMotion VRR & fast 64-bit SWAR dirty-rect
 *    blitter supporting both 32-bit BGRA and 30-bit X2R10G10B10/X2B10G10R10
 *  - Hardware VSync interrupt / ScanLine pacing (60 Hz & 120 Hz ProMotion)
 *  - Multi-engine WDDM node topology (3D + Async Compute + Copy/Blit)
 *  - Context-isolated TDR recovery & clean D0/D3 power state transitions
 */

#define AGX_KMDOD_DEFINE_GUIDS 1
#include "agx_kmdod.h"

#ifdef _KERNEL_MODE

#define AGX_KMDOD_STACK_MOVES 32u
#define AGX_KMDOD_STACK_DIRTY 64u

static KDEFERRED_ROUTINE AgxKmdodVsyncTimerDpc;

static uint64_t AgxQueryNowNs(_In_ const AGX_KMDOD_ADAPTER *Adapter)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER cnt = KeQueryPerformanceCounter(&freq);
    if (Adapter != NULL && Adapter->QpcFrequency.QuadPart > 0) {
        freq = Adapter->QpcFrequency;
    }
    if (freq.QuadPart <= 0) {
        return 0ULL;
    }
    const uint64_t ticks = (uint64_t)cnt.QuadPart;
    const uint64_t hz    = (uint64_t)freq.QuadPart;
    const uint64_t sec   = ticks / hz;
    const uint64_t rem   = ticks % hz;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / hz;
}

static uint64_t AgxQueryNowMs(_In_ const AGX_KMDOD_ADAPTER *Adapter)
{
    return AgxQueryNowNs(Adapter) / 1000000ULL;
}

static BOOLEAN AgxReadRegDword(
    _In_  const UNICODE_STRING *KeyPath,
    _In_  PCWSTR                ValueName,
    _Out_ PULONG                OutValue)
{
    PAGED_CODE();

    if (KeyPath == NULL || KeyPath->Buffer == NULL ||
        ValueName == NULL || OutValue == NULL) {
        return FALSE;
    }

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(
        &oa,
        (PUNICODE_STRING)KeyPath,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL,
        NULL);

    HANDLE hKey = NULL;
    NTSTATUS status = ZwOpenKey(&hKey, KEY_READ, &oa);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    UNICODE_STRING valName;
    RtlInitUnicodeString(&valName, ValueName);

    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG resultLen = 0u;
    status = ZwQueryValueKey(
        hKey,
        &valName,
        KeyValuePartialInformation,
        buf,
        sizeof(buf),
        &resultLen);
    ZwClose(hKey);

    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    const KEY_VALUE_PARTIAL_INFORMATION *info =
        (const KEY_VALUE_PARTIAL_INFORMATION *)buf;
    if (info->Type != REG_DWORD || info->DataLength < sizeof(ULONG)) {
        return FALSE;
    }

    ULONG val = 0u;
    RtlCopyMemory(&val, info->Data, sizeof(ULONG));
    *OutValue = val;
    return TRUE;
}

/*
 * Lightweight PASSIVE_LEVEL diagnostic telemetry written into
 * HKLM\SYSTEM\CurrentControlSet\Enum\<InstanceId>\Device Parameters
 * so live DDI progress and failure codes are readable via `reg query` over VLink.
 * Strictly zero hot-path overhead (deduplicated / milestone-gated).
 */
static VOID AgxDiagSetDwordInKey(
    _In_ HANDLE hKey,
    _In_ PCWSTR ValueName,
    _In_ ULONG  Value)
{
    PAGED_CODE();
    if (hKey == NULL || ValueName == NULL) {
        return;
    }

    UNICODE_STRING valName;
    RtlInitUnicodeString(&valName, ValueName);
    ULONG data = Value;
    (void)ZwSetValueKey(hKey, &valName, 0u, REG_DWORD, &data, sizeof(data));
}

static VOID AgxDiagTraceDdi(
    _Inout_opt_ PAGX_KMDOD_ADAPTER Adapter,
    _In_        ULONG              DdiCode)
{
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (Adapter->LastDdi == DdiCode) {
        return;
    }
    Adapter->LastDdi = DdiCode;

    HANDLE hKey = NULL;
    NTSTATUS st = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE,
        &hKey);
    if (NT_SUCCESS(st) && hKey != NULL) {
        AgxDiagSetDwordInKey(hKey, L"AgxLastDdi", DdiCode);
        ZwClose(hKey);
    }
}

static VOID AgxDiagRecordFailure(
    _Inout_opt_ PAGX_KMDOD_ADAPTER Adapter,
    _In_        ULONG              DdiCode,
    _In_        NTSTATUS           Status)
{
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Adapter->LastDdi    = DdiCode;
    Adapter->FailDdi    = DdiCode;
    Adapter->FailStatus = (ULONG)Status;

    HANDLE hKey = NULL;
    NTSTATUS st = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE,
        &hKey);
    if (NT_SUCCESS(st) && hKey != NULL) {
        AgxDiagSetDwordInKey(hKey, L"AgxLastDdi", DdiCode);
        AgxDiagSetDwordInKey(hKey, L"AgxFailDdi", DdiCode);
        AgxDiagSetDwordInKey(hKey, L"AgxFailStatus", (ULONG)Status);
        ZwClose(hKey);
    }
}

static VOID AgxDiagFlushStartSummary(_Inout_opt_ PAGX_KMDOD_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Adapter->LastDdi = AGX_DDI_START_DEVICE;

    HANDLE hKey = NULL;
    NTSTATUS st = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE,
        &hKey);
    if (NT_SUCCESS(st) && hKey != NULL) {
        AgxDiagSetDwordInKey(hKey, L"AgxLastDdi", Adapter->LastDdi);
        AgxDiagSetDwordInKey(hKey, L"AgxFailDdi", Adapter->FailDdi);
        AgxDiagSetDwordInKey(hKey, L"AgxFailStatus", Adapter->FailStatus);
        AgxDiagSetDwordInKey(hKey, L"AgxStartFlags", Adapter->StartFlags);
        AgxDiagSetDwordInKey(hKey, L"AgxPostDispW", Adapter->PostDisplayInfo.Width);
        AgxDiagSetDwordInKey(hKey, L"AgxPostDispH", Adapter->PostDisplayInfo.Height);
        AgxDiagSetDwordInKey(hKey, L"AgxCommitCount", Adapter->CommitCount);
        AgxDiagSetDwordInKey(hKey, L"AgxPresentCount", Adapter->PresentCount);
        ZwClose(hKey);
    }
}

static VOID AgxDiagFlushCounters(
    _Inout_opt_ PAGX_KMDOD_ADAPTER Adapter,
    _In_        ULONG              DdiCode)
{
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Adapter->LastDdi = DdiCode;

    HANDLE hKey = NULL;
    NTSTATUS st = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE,
        &hKey);
    if (NT_SUCCESS(st) && hKey != NULL) {
        AgxDiagSetDwordInKey(hKey, L"AgxLastDdi", DdiCode);
        AgxDiagSetDwordInKey(hKey, L"AgxCommitCount", Adapter->CommitCount);
        AgxDiagSetDwordInKey(hKey, L"AgxPresentCount", Adapter->PresentCount);
        ZwClose(hKey);
    }
}

static VOID AgxWriteRegAnsiStr(
    _In_ HANDLE hKey,
    _In_ PCWSTR ValueName,
    _In_ PCSTR  AnsiValue)
{
    PAGED_CODE();
    if (hKey == NULL || ValueName == NULL || AnsiValue == NULL) {
        return;
    }

    ANSI_STRING    ansiStr;
    UNICODE_STRING uniStr;
    UNICODE_STRING name;
    RtlInitAnsiString(&ansiStr, AnsiValue);
    RtlInitUnicodeString(&name, ValueName);
    if (NT_SUCCESS(RtlAnsiStringToUnicodeString(&uniStr, &ansiStr, TRUE))) {
        (void)ZwSetValueKey(
            hKey, &name, 0u, REG_SZ, uniStr.Buffer, uniStr.MaximumLength);
        RtlFreeUnicodeString(&uniStr);
    }
}

/* Populate Display Adapter Properties HardwareInformation.* (modeled on WDK bdd.cxx) */
static VOID AgxRegisterHardwareInfo(_In_opt_ const AGX_KMDOD_ADAPTER *Adapter)
{
    PAGED_CODE();
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        Adapter->HwProfile == NULL) {
        return;
    }

    HANDLE hKey = NULL;
    NTSTATUS st = IoOpenDeviceRegistryKey(
        Adapter->PhysicalDeviceObject,
        PLUGPLAY_REGKEY_DRIVER,
        KEY_SET_VALUE,
        &hKey);
    if (!NT_SUCCESS(st) || hKey == NULL) {
        return;
    }

    AgxWriteRegAnsiStr(hKey, L"HardwareInformation.ChipType",
                       Adapter->HwProfile->arch_name);
    AgxWriteRegAnsiStr(hKey, L"HardwareInformation.DacType",
                       "Apple DCP Integrated RAMDAC");
    AgxWriteRegAnsiStr(hKey, L"HardwareInformation.AdapterString",
                       Adapter->HwProfile->marketing_name);
    AgxWriteRegAnsiStr(hKey, L"HardwareInformation.BiosString",
                       "AsiWin UEFI GOP / Apple DCP");
    AgxDiagSetDwordInKey(hKey, L"HardwareInformation.MemorySize", 0u);
    ZwClose(hKey);
}

/*
 * Detect the exact Apple Silicon SoC profile using strict priority order:
 *   1. SoC-specific ACPI _HID via IoGetDeviceProperty(DevicePropertyHardwareID)
 *      (e.g., APG08112 -> M2 T8112 vs APG08103 -> M1 T8103 vs APG06041 -> M4 Max)
 *   2. Translated / platform interrupt (e.g., EL2 SPI 714 -> M2 T8112)
 *   3. Unique MMIO (base + size) / base fallback
 *
 * Prevents the M1/M2 collision where both T8103 and T8112 share sgx.base=0x204000000.
 */
#define AGX_DETECT_MAX_HWIDS  16u
#define AGX_DETECT_HWID_CHARS 96u
#define AGX_DETECT_MAX_RES    16u

static const agx_hw_profile_t *AgxDetectProfileFromResources(
    _In_opt_ PDEVICE_OBJECT          PhysicalDeviceObject,
    _In_opt_ const DXGK_DEVICE_INFO *DeviceInfo)
{
    PAGED_CODE();

    CHAR        hwidAscii[AGX_DETECT_MAX_HWIDS][AGX_DETECT_HWID_CHARS];
    const char *hwidPtrs[AGX_DETECT_MAX_HWIDS];
    uint32_t    hwidCount = 0u;

    uint32_t irqs[AGX_DETECT_MAX_RES];
    uint32_t irqCount = 0u;

    uint64_t mmioBases[AGX_DETECT_MAX_RES];
    uint64_t mmioSizes[AGX_DETECT_MAX_RES];
    uint32_t mmioCount = 0u;

    PDEVICE_OBJECT pdo = (PhysicalDeviceObject != NULL)
                             ? PhysicalDeviceObject
                             : ((DeviceInfo != NULL) ? DeviceInfo->PhysicalDeviceObject : NULL);

    if (pdo != NULL) {
        WCHAR  stackBuf[256];
        PWSTR  propBuf  = stackBuf;
        ULONG  bufBytes = sizeof(stackBuf);
        ULONG  reqBytes = 0u;
        BOOLEAN heapAlloc = FALSE;

        RtlZeroMemory(stackBuf, sizeof(stackBuf));
        NTSTATUS propStatus = IoGetDeviceProperty(
            pdo,
            DevicePropertyHardwareID,
            bufBytes,
            propBuf,
            &reqBytes);

        if (propStatus == STATUS_BUFFER_TOO_SMALL &&
            reqBytes > sizeof(stackBuf) && reqBytes <= 4096u) {
            propBuf = (PWSTR)ExAllocatePool2(
                POOL_FLAG_PAGED, reqBytes, AGX_KMDOD_POOL_TAG);
            if (propBuf != NULL) {
                heapAlloc = TRUE;
                bufBytes  = reqBytes;
                RtlZeroMemory(propBuf, bufBytes);
                propStatus = IoGetDeviceProperty(
                    pdo,
                    DevicePropertyHardwareID,
                    bufBytes,
                    propBuf,
                    &reqBytes);
            }
        }

        if (NT_SUCCESS(propStatus) && propBuf != NULL && reqBytes >= sizeof(WCHAR)) {
            const ULONG totalChars =
                ((reqBytes <= bufBytes) ? reqBytes : bufBytes) / (ULONG)sizeof(WCHAR);
            ULONG pos = 0u;
            while (pos < totalChars && propBuf[pos] != L'\0' &&
                   hwidCount < AGX_DETECT_MAX_HWIDS) {
                ULONG outIdx = 0u;
                while (pos < totalChars && propBuf[pos] != L'\0') {
                    const WCHAR wc = propBuf[pos++];
                    if (outIdx + 1u < AGX_DETECT_HWID_CHARS) {
                        hwidAscii[hwidCount][outIdx++] =
                            (wc >= 0x20u && wc <= 0x7Eu) ? (CHAR)wc : '?';
                    }
                }
                hwidAscii[hwidCount][outIdx] = '\0';
                if (outIdx > 0u) {
                    hwidPtrs[hwidCount] = hwidAscii[hwidCount];
                    ++hwidCount;
                }
                if (pos < totalChars && propBuf[pos] == L'\0') {
                    ++pos;
                }
            }
        }

        if (heapAlloc && propBuf != NULL) {
            ExFreePoolWithTag(propBuf, AGX_KMDOD_POOL_TAG);
        }
    }

    if (DeviceInfo != NULL &&
        DeviceInfo->TranslatedResourceList != NULL &&
        DeviceInfo->TranslatedResourceList->Count > 0u) {
        const CM_FULL_RESOURCE_DESCRIPTOR *full =
            &DeviceInfo->TranslatedResourceList->List[0];
        for (ULONG i = 0u; i < full->PartialResourceList.Count; ++i) {
            const CM_PARTIAL_RESOURCE_DESCRIPTOR *desc =
                &full->PartialResourceList.PartialDescriptors[i];
            if (desc->Type == CmResourceTypeInterrupt &&
                irqCount < AGX_DETECT_MAX_RES) {
                irqs[irqCount++] = (uint32_t)desc->u.Interrupt.Vector;
            } else if (desc->Type == CmResourceTypeMemory &&
                       mmioCount < AGX_DETECT_MAX_RES) {
                mmioBases[mmioCount] = (uint64_t)desc->u.Memory.Start.QuadPart;
                mmioSizes[mmioCount] = (uint64_t)desc->u.Memory.Length;
                ++mmioCount;
            } else if (desc->Type == CmResourceTypeMemoryLarge &&
                       mmioCount < AGX_DETECT_MAX_RES) {
                mmioBases[mmioCount] = (uint64_t)desc->u.Memory.Start.QuadPart;
                mmioSizes[mmioCount] = 0ULL;
                ++mmioCount;
            }
        }
    }

    const agx_hw_profile_t *detected = agx_hw_profile_detect(
        (hwidCount > 0u) ? hwidPtrs : NULL,
        hwidCount,
        (irqCount > 0u) ? irqs : NULL,
        irqCount,
        (mmioCount > 0u) ? mmioBases : NULL,
        (mmioCount > 0u) ? mmioSizes : NULL,
        mmioCount);

    if (detected != NULL) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleAgx: Detected SoC %s (%s / %s, %u cores, %u MHz, hwids=%u, irqs=%u, mmio=%u)\n",
                   detected->soc_name,
                   detected->arch_name,
                   detected->marketing_name,
                   detected->max_gpu_cores,
                   detected->power.turbo_freq_mhz,
                   hwidCount,
                   irqCount,
                   mmioCount);
    }
    return detected;
}

static VOID AgxUnmapPanelFramebuffer(_Inout_ PAGX_KMDOD_ADAPTER Adapter);

static NTSTATUS AgxMapPanelFramebuffer(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    const DXGK_DISPLAY_INFORMATION *info = &Adapter->PostDisplayInfo;
    if (info->PhysicAddress.QuadPart <= 0 || info->Width == 0u ||
        info->Height == 0u || (info->Pitch & 3u) != 0u ||
        (ULONGLONG)info->Pitch < (ULONGLONG)info->Width * 4ULL ||
        (ULONGLONG)info->Pitch > ((ULONGLONG)SIZE_MAX / (ULONGLONG)info->Height)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Prevent MmMapIoSpaceEx leak on StartDevice retry/restart */
    AgxUnmapPanelFramebuffer(Adapter);

    const SIZE_T fb_bytes = (SIZE_T)info->Pitch * (SIZE_T)info->Height;
    PVOID mapped = MmMapIoSpaceEx(
        info->PhysicAddress,
        fb_bytes,
        PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (mapped == NULL) {
        /* Fallback to non-cached mapping per Microsoft KMDOD bdd_util.cxx:74 */
        mapped = MmMapIoSpaceEx(
            info->PhysicAddress,
            fb_bytes,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (mapped == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    Adapter->PanelPhysBase    = info->PhysicAddress;
    Adapter->PanelMappedBytes = fb_bytes;
    Adapter->PanelVirtBase    = mapped;

    Adapter->PanelSurface.base         = mapped;
    Adapter->PanelSurface.width        = info->Width;
    Adapter->PanelSurface.height       = info->Height;
    Adapter->PanelSurface.stride_bytes = info->Pitch;
    Adapter->PanelSurface.format       = Adapter->PanelFormat;
    return STATUS_SUCCESS;
}

static VOID AgxUnmapPanelFramebuffer(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    if (Adapter->PanelVirtBase != NULL) {
        MmUnmapIoSpace(Adapter->PanelVirtBase, Adapter->PanelMappedBytes);
        Adapter->PanelVirtBase     = NULL;
        Adapter->PanelMappedBytes  = 0u;
        Adapter->PanelSurface.base = NULL;
    }
    if (Adapter->ExtDisplayVirtBase != NULL) {
        MmUnmapIoSpace(Adapter->ExtDisplayVirtBase, Adapter->ExtDisplayMappedBytes);
        Adapter->ExtDisplayVirtBase     = NULL;
        Adapter->ExtDisplayMappedBytes  = 0u;
        Adapter->ExtDisplaySurface.base = NULL;
    }
}

static VOID AgxUnmapEl2BlMmio(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    if (Adapter != NULL && Adapter->BlMmioVa != NULL) {
        MmUnmapIoSpace(Adapter->BlMmioVa, AGX_EL2_BL_MMIO_SIZE);
        Adapter->BlMmioVa    = NULL;
        Adapter->BlMmioValid = FALSE;
        Adapter->BlCaps      = 0u;
    }
}

static VOID AgxMapEl2BlMmio(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    AgxUnmapEl2BlMmio(Adapter);

    PHYSICAL_ADDRESS blPhys;
    blPhys.QuadPart = (LONGLONG)AGX_EL2_BL_MMIO_PA;
    PVOID blVa = MmMapIoSpaceEx(
        blPhys,
        AGX_EL2_BL_MMIO_SIZE,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (blVa == NULL) {
        return;
    }

    const ULONG caps = READ_REGISTER_ULONG((PULONG)((PUCHAR)blVa + AGX_EL2_BL_OFF_CAPS));
    if ((caps & AGX_EL2_BL_MAGIC_MASK) == AGX_EL2_BL_MAGIC_VAL) {
        Adapter->BlMmioVa    = blVa;
        Adapter->BlMmioValid = TRUE;
        Adapter->BlCaps      = caps;
    } else {
        MmUnmapIoSpace(blVa, AGX_EL2_BL_MMIO_SIZE);
    }
}

/*
 * High-resolution KTIMER / KDPC VSync pacing fallback (60 Hz = 16.667 ms /
 * 120 Hz ProMotion = 8.333 ms). Must be called at IRQL <= DISPATCH_LEVEL.
 */
static VOID AgxKmdodArmVsyncTimer(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    if (Adapter == NULL || !Adapter->Started ||
        Adapter->PowerState != PowerDeviceD0 ||
        !Adapter->EnableVsyncPacing || Adapter->HasHardwareVsyncIrq ||
        !Adapter->WddmCtrl.initialized || !Adapter->WddmCtrl.vsync.enabled) {
        return;
    }

    const uint64_t due100ns = agx_wddm_compute_next_vsync_due_100ns(
        &Adapter->WddmCtrl, AgxQueryNowNs(Adapter));
    LARGE_INTEGER dueTime;
    dueTime.QuadPart = -(LONGLONG)due100ns;

    InterlockedExchange(&Adapter->VsyncTimerActive, 1);
    (void)KeSetTimer(&Adapter->VsyncTimer, dueTime, &Adapter->VsyncDpc);
}

static VOID AgxKmdodDisarmVsyncTimer(
    _Inout_ PAGX_KMDOD_ADAPTER Adapter,
    _In_    BOOLEAN            FlushDpcs)
{
    if (Adapter == NULL) {
        return;
    }
    InterlockedExchange(&Adapter->VsyncTimerActive, 0);
    (void)KeCancelTimer(&Adapter->VsyncTimer);
    if (FlushDpcs && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        /* First flush drains any in-flight DPC that observed VsyncTimerActive == 1
         * and called KeSetTimer before we cleared it; second cancel+flush ensures
         * no re-armed timer remains queued prior to adapter teardown. */
        KeFlushQueuedDpcs();
        (void)KeCancelTimer(&Adapter->VsyncTimer);
        KeFlushQueuedDpcs();
    }
}

static VOID AgxKmdodSyncVsyncTimer(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    if (Adapter == NULL || !Adapter->WddmCtrl.initialized) {
        return;
    }
    if (Adapter->WddmCtrl.vsync.enabled && Adapter->Started &&
        Adapter->PowerState == PowerDeviceD0 &&
        Adapter->EnableVsyncPacing && !Adapter->HasHardwareVsyncIrq) {
        AgxKmdodArmVsyncTimer(Adapter);
    } else {
        AgxKmdodDisarmVsyncTimer(Adapter, FALSE);
    }
}

typedef struct _AGX_VSYNC_SYNC_CTX {
    PAGX_KMDOD_ADAPTER              Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Notify;
} AGX_VSYNC_SYNC_CTX, *PAGX_VSYNC_SYNC_CTX;

static BOOLEAN AgxKmdodSyncVsyncNotifyRoutine(_In_ PVOID Context)
{
    PAGX_VSYNC_SYNC_CTX syncCtx = (PAGX_VSYNC_SYNC_CTX)Context;
    if (syncCtx == NULL || syncCtx->Adapter == NULL ||
        syncCtx->Adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL) {
        return FALSE;
    }
    syncCtx->Adapter->DxgkInterface.DxgkCbNotifyInterrupt(
        syncCtx->Adapter->DxgkInterface.DeviceHandle, &syncCtx->Notify);
    return TRUE;
}

static VOID AgxKmdodVsyncTimerDpc(
    _In_     PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)DeferredContext;
    if (adapter == NULL || !adapter->Started ||
        adapter->PowerState != PowerDeviceD0 ||
        !adapter->WddmCtrl.initialized ||
        !adapter->WddmCtrl.vsync.enabled ||
        InterlockedCompareExchange(&adapter->VsyncTimerActive, 1, 1) == 0) {
        return;
    }

    const uint64_t nowNs = AgxQueryNowNs(adapter);
    if (agx_wddm_process_vsync_irq(&adapter->WddmCtrl, nowNs,
                                   adapter->FwQueueMgr.completed_wddm_fence,
                                   NULL)) {
        AGX_VSYNC_SYNC_CTX syncCtx;
        RtlZeroMemory(&syncCtx, sizeof(syncCtx));
        syncCtx.Adapter = adapter;
        /* KMDOD MUST report DXGK_INTERRUPT_DISPLAYONLY_VSYNC (not CRTC_VSYNC) */
        syncCtx.Notify.InterruptType                  = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
        syncCtx.Notify.DisplayOnlyVsync.VidPnTargetId = AGX_KMDOD_PANEL_CHILD_UID;

        /* WDDM requires DxgkCbNotifyInterrupt at DIRQL via DxgkCbSynchronizeExecution
         * whenever an interrupt object is connected (prevents BugCheck 0x119). */
        BOOLEAN notified = FALSE;
        if (adapter->DxgkInterface.DxgkCbSynchronizeExecution != NULL &&
            adapter->DxgkInterface.DxgkCbNotifyInterrupt != NULL) {
            BOOLEAN syncRet = FALSE;
            NTSTATUS syncStatus = adapter->DxgkInterface.DxgkCbSynchronizeExecution(
                adapter->DxgkInterface.DeviceHandle,
                AgxKmdodSyncVsyncNotifyRoutine,
                &syncCtx,
                0u,
                &syncRet);
            if (NT_SUCCESS(syncStatus) && syncRet) {
                notified = TRUE;
            }
        }
        if (notified && adapter->DxgkInterface.DxgkCbNotifyDpc != NULL) {
            adapter->DxgkInterface.DxgkCbNotifyDpc(
                adapter->DxgkInterface.DeviceHandle);
        }
    }

    /* Re-arm drift-compensated timer for next phase-locked 60/120 Hz VSync edge */
    if (adapter->Started && adapter->PowerState == PowerDeviceD0 &&
        adapter->WddmCtrl.vsync.enabled &&
        InterlockedCompareExchange(&adapter->VsyncTimerActive, 1, 1) != 0) {
        const uint64_t nextDue100ns = agx_wddm_compute_next_vsync_due_100ns(
            &adapter->WddmCtrl, AgxQueryNowNs(adapter));
        LARGE_INTEGER dueTime;
        dueTime.QuadPart = -(LONGLONG)nextDue100ns;
        (void)KeSetTimer(&adapter->VsyncTimer, dueTime, &adapter->VsyncDpc);
    }
}

static VOID AgxBrightnessInterfaceReference(_In_ PVOID Context)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter != NULL) {
        InterlockedIncrement(&adapter->BrightnessInterfaceRefCount);
    }
}

static VOID AgxBrightnessInterfaceDereference(_In_ PVOID Context)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter != NULL) {
        InterlockedDecrement(&adapter->BrightnessInterfaceRefCount);
    }
}

#pragma code_seg(push)
#pragma code_seg("INIT")

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA initData;
    RtlZeroMemory(&initData, sizeof(initData));

    /* Exact WDDM 1.2 / Win8 KMDOD interface contract (matching Microsoft SampleDisplay
     * & Red Hat viogpudo; avoids Code 43 from claiming WDDM 2.x/3.x DDIs on a KMDOD). */
    initData.Version = DXGKDDI_INTERFACE_VERSION_WIN8;

    initData.DxgkDdiAddDevice                       = AgxKmdodAddDevice;
    initData.DxgkDdiStartDevice                     = AgxKmdodStartDevice;
    initData.DxgkDdiStopDevice                      = AgxKmdodStopDevice;
    initData.DxgkDdiResetDevice                     = AgxKmdodResetDevice;
    initData.DxgkDdiRemoveDevice                    = AgxKmdodRemoveDevice;
    initData.DxgkDdiDispatchIoRequest               = AgxKmdodDispatchIoRequest;
    initData.DxgkDdiInterruptRoutine                = AgxKmdodInterruptRoutine;
    initData.DxgkDdiDpcRoutine                      = AgxKmdodDpcRoutine;
    initData.DxgkDdiQueryChildRelations             = AgxKmdodQueryChildRelations;
    initData.DxgkDdiQueryChildStatus                = AgxKmdodQueryChildStatus;
    initData.DxgkDdiQueryDeviceDescriptor           = AgxKmdodQueryDeviceDescriptor;
    initData.DxgkDdiSetPowerState                   = AgxKmdodSetPowerState;
    initData.DxgkDdiUnload                          = AgxKmdodUnload;
    initData.DxgkDdiQueryInterface                  = AgxKmdodQueryInterface;
    initData.DxgkDdiQueryAdapterInfo                = AgxKmdodQueryAdapterInfo;
    initData.DxgkDdiSetPointerPosition              = AgxKmdodSetPointerPosition;
    initData.DxgkDdiSetPointerShape                 = AgxKmdodSetPointerShape;
    initData.DxgkDdiEscape                          = AgxKmdodEscape;
    initData.DxgkDdiIsSupportedVidPn                = AgxKmdodIsSupportedVidPn;
    initData.DxgkDdiRecommendFunctionalVidPn        = AgxKmdodRecommendFunctionalVidPn;
    initData.DxgkDdiEnumVidPnCofuncModality         = AgxKmdodEnumVidPnCofuncModality;
    initData.DxgkDdiSetVidPnSourceVisibility        = AgxKmdodSetVidPnSourceVisibility;
    initData.DxgkDdiCommitVidPn                     = AgxKmdodCommitVidPn;
    initData.DxgkDdiUpdateActiveVidPnPresentPath    = AgxKmdodUpdateActiveVidPnPresentPath;
    initData.DxgkDdiRecommendMonitorModes           = AgxKmdodRecommendMonitorModes;
    initData.DxgkDdiQueryVidPnHWCapability          = AgxKmdodQueryVidPnHWCapability;
    initData.DxgkDdiPresentDisplayOnly              = AgxKmdodPresentDisplayOnly;
    initData.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        AgxKmdodStopDeviceAndReleasePostDisplayOwnership;
    initData.DxgkDdiSystemDisplayEnable             = AgxKmdodSystemDisplayEnable;
    initData.DxgkDdiSystemDisplayWrite              = AgxKmdodSystemDisplayWrite;

    /* Per WDK KMDDOD_INITIALIZATION_DATA & Saving Energy with VSync Control:
     * When a KMDOD does not have a real hardware display VSync interrupt,
     * DxgkDdiControlInterrupt and DxgkDdiGetScanLine MUST remain NULL (matching
     * Microsoft bdd_ddi.cxx and Red Hat viogpudo), and VideoSignalInfo frequencies
     * MUST use D3DKMDT_FREQUENCY_NOTSPECIFIED so dxgkrnl simulates VSync cleanly. */

    return DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &initData);
}

#pragma code_seg(pop)

VOID APIENTRY AgxKmdodUnload(VOID)
{
    PAGED_CODE();
}

NTSTATUS APIENTRY AgxKmdodAddDevice(
    _In_     PDEVICE_OBJECT PhysicalDeviceObject,
    _Outptr_ PVOID         *MiniportDeviceContext)
{
    PAGED_CODE();

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*adapter), AGX_KMDOD_POOL_TAG);
    if (adapter == NULL) {
        *MiniportDeviceContext = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(adapter, sizeof(*adapter));
    adapter->PhysicalDeviceObject       = PhysicalDeviceObject;
    adapter->PanelFormat                = DCP_FMT_B8G8R8X8;
    adapter->TargetRefreshHz            = 60u;
    adapter->EnableDirectFlip           = TRUE;
    adapter->EnableGpuBoost             = TRUE;
    adapter->EnableVsyncPacing          = FALSE;
    adapter->HasHardwareVsyncIrq        = FALSE;
    adapter->SmoothBrightnessEnabled    = TRUE;
    adapter->BacklightOptLevel          = DxgkBacklightOptimizationDisable;
    adapter->CurrentBrightnessMillinits =
        agx_wddm_brightness_pct_to_millinits(AGX_BRIGHTNESS_DEFAULT_AC);
    adapter->PowerState                 = PowerDeviceD0;
    (void)KeQueryPerformanceCounter(&adapter->QpcFrequency);
    KeInitializeTimer(&adapter->VsyncTimer);
    KeInitializeDpc(&adapter->VsyncDpc, AgxKmdodVsyncTimerDpc, adapter);
    ExInitializeFastMutex(&adapter->DrmBridgeLock);

    AgxDiagTraceDdi(adapter, AGX_DDI_ADD_DEVICE);
    *MiniportDeviceContext = adapter;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodRemoveDevice(_In_ PVOID MiniportDeviceContext)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter != NULL) {
        AgxDiagFlushCounters(adapter, AGX_DDI_REMOVE_DEVICE);
        adapter->Started = FALSE;
        AgxKmdodDisarmVsyncTimer(adapter, TRUE);
        ExAcquireFastMutex(&adapter->DrmBridgeLock);
        agx_drm_bridge_shutdown(&adapter->DrmBridge);
        if (adapter->DrmLeafPool != NULL) {
            ExFreePoolWithTag(adapter->DrmLeafPool, AGX_KMDOD_POOL_TAG);
            adapter->DrmLeafPool      = NULL;
            adapter->DrmLeafPoolCount = 0u;
        }
        ExReleaseFastMutex(&adapter->DrmBridgeLock);
        AgxUnmapEl2BlMmio(adapter);
        AgxUnmapPanelFramebuffer(adapter);
        ExFreePoolWithTag(adapter, AGX_KMDOD_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodStartDevice(
    _In_  PVOID              MiniportDeviceContext,
    _In_  PDXGK_START_INFO   DxgkStartInfo,
    _In_  PDXGKRNL_INTERFACE DxgkInterface,
    _Out_ PULONG             NumberOfVideoPresentSources,
    _Out_ PULONG             NumberOfChildren)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(DxgkStartInfo);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    adapter->FailDdi      = 0u;
    adapter->FailStatus   = 0u;
    adapter->StartFlags   = 0u;
    adapter->CommitCount  = 0u;
    adapter->PresentCount = 0u;

    /* Copy only DxgkInterface->Size bytes: WDK 28000 (WDDM 3.x) sizeof(DXGKRNL_INTERFACE)
     * is larger than the WDDM 1.2 (WIN8) DXGKRNL_INTERFACE passed by dxgkrnl! */
    RtlZeroMemory(&adapter->DxgkInterface, sizeof(adapter->DxgkInterface));
    {
        const SIZE_T ifaceSz =
            (DxgkInterface->Size > 0u && DxgkInterface->Size < sizeof(adapter->DxgkInterface))
                ? (SIZE_T)DxgkInterface->Size
                : sizeof(adapter->DxgkInterface);
        RtlCopyMemory(&adapter->DxgkInterface, DxgkInterface, ifaceSz);
    }

    if (adapter->DxgkInterface.DxgkCbGetDeviceInformation == NULL) {
        AgxDiagRecordFailure(adapter, AGX_DDI_START_DEVICE, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS status = adapter->DxgkInterface.DxgkCbGetDeviceInformation(
        adapter->DxgkInterface.DeviceHandle, &adapter->DeviceInfo);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_START_DEVICE, status);
        return status;
    }

    adapter->HwProfile = AgxDetectProfileFromResources(
        adapter->PhysicalDeviceObject, &adapter->DeviceInfo);
    if (!agx_hw_profile_validate(adapter->HwProfile)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_START_DEVICE, STATUS_DEVICE_CONFIGURATION_ERROR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (adapter->HwProfile->id == AGX_PROFILE_G14G_T8112) {
        adapter->StartFlags |= AGX_START_FLAG_SOC_T8112;
    }

    /* Non-fatal: register Display Adapter Properties strings in driver key */
    AgxRegisterHardwareInfo(adapter);

    /* Read optional INF registry settings (DcpPixelFormat, refresh, boost) */
    ULONG regVal = 0u;
    if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                        L"DcpPixelFormat", &regVal)) {
        if (regVal == 0u) {
            adapter->PanelFormat = DCP_FMT_B8G8R8X8;
        } else if (regVal == 2u) {
            adapter->PanelFormat = DCP_FMT_X2B10G10R10;
        } else {
            adapter->PanelFormat = DCP_FMT_X2R10G10B10;
        }
    }

    /* Map EL2 virtual Backlight / Shadow FB Capabilities MMIO @ 0xF4008000 once.
     * When EL2 hv_win_fb_shadow advertises SHADOW_BGRX8 (bit 7 of +0x0C), auto-select
     * B8G8R8X8 so EL2 owns the 10-bit Retina + brightness LUT conversion cleanly. */
    AgxMapEl2BlMmio(adapter);
    if (adapter->BlMmioValid) {
        adapter->StartFlags |= AGX_START_FLAG_EL2_MMIO_VALID;
        if ((adapter->BlCaps & AGX_EL2_BL_CAP_SHADOW_BGRX8) != 0u) {
            adapter->PanelFormat = DCP_FMT_B8G8R8X8;
            adapter->StartFlags |= AGX_START_FLAG_SHADOW_BGRX8;
        }
    }
    if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                        L"TargetRefreshHz", &regVal) &&
        regVal >= AGX_DF_PROMOTION_MIN_HZ &&
        regVal <= AGX_DF_PROMOTION_MAX_HZ) {
        adapter->TargetRefreshHz = regVal;
    } else if (agx_hw_profile_has_cap(adapter->HwProfile, AGX_CAP_PROMOTION_120HZ)) {
        adapter->TargetRefreshHz = AGX_DF_PROMOTION_MAX_HZ;
    }
    if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                        L"EnableDirectFlip", &regVal)) {
        adapter->EnableDirectFlip = (regVal != 0u) ? TRUE : FALSE;
    }
    if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                        L"EnableGpuBoost", &regVal)) {
        adapter->EnableGpuBoost = (regVal != 0u) ? TRUE : FALSE;
    }
    if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                        L"EnableVsyncPacing", &regVal)) {
        adapter->EnableVsyncPacing = (regVal != 0u) ? TRUE : FALSE;
    }

    /* Enforce VMID 1 guest isolation policy with SoC-accurate DRAM base:
     * M1/M2/M3 use 0x800000000 (36-bit/40-bit PA); M4/M4 Max use 0x10000000000 (42-bit PA). */
    const uint64_t socDramBase =
        (adapter->HwProfile != NULL && adapter->HwProfile->uat_pa_bits >= 42u)
            ? 0x10000000000ULL
            : 0x800000000ULL;
    adapter->VmidPolicy = agx_vmid_policy_default(socDramBase);
    (void)agx_uat_ctx_mgr_init(
        &adapter->UatCtxMgr, adapter->HwProfile, &adapter->VmidPolicy);

    /* Initialize GPU P-State Boost Governor & unlock ASC P-max OPP initdata */
    const agx_power_mode_t pwrMode = adapter->EnableGpuBoost
                                         ? AGX_PWR_MODE_BALANCED
                                         : AGX_PWR_MODE_POWER_SAVER;
    (void)agx_power_gov_init(&adapter->PowerGov, adapter->HwProfile, pwrMode);
    (void)agx_power_gov_apply_initdata(&adapter->PowerGov, NULL);

    /* Initialize multi-channel firmware queue & TVB auto-scaler */
    (void)agx_fw_queue_mgr_init(&adapter->FwQueueMgr, adapter->HwProfile, NULL);

    /* Initialize Asahi-DRM Kernel Bridge (D3DKMTEscape -> Honeykrisp / Vulkan ICD) */
    ExAcquireFastMutex(&adapter->DrmBridgeLock);
    agx_drm_bridge_shutdown(&adapter->DrmBridge);
    if (adapter->DrmLeafPool == NULL) {
        const SIZE_T poolBytes =
            (SIZE_T)AGX_DRM_DEFAULT_LEAF_POOL * sizeof(agx_uat_leaf_table_t);
        adapter->DrmLeafPool = (agx_uat_leaf_table_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, poolBytes, AGX_KMDOD_POOL_TAG);
        if (adapter->DrmLeafPool != NULL) {
            adapter->DrmLeafPoolCount = AGX_DRM_DEFAULT_LEAF_POOL;
        } else {
            adapter->DrmLeafPoolCount = 0u;
        }
    }
    if (adapter->DrmLeafPool != NULL && adapter->DrmLeafPoolCount > 0u) {
        RtlZeroMemory(adapter->DrmLeafPool,
                      (SIZE_T)adapter->DrmLeafPoolCount * sizeof(agx_uat_leaf_table_t));
        (void)agx_drm_bridge_init(&adapter->DrmBridge,
                                  adapter->HwProfile,
                                  &adapter->UatCtxMgr,
                                  &adapter->FwQueueMgr,
                                  &adapter->PowerGov,
                                  adapter->DrmLeafPool,
                                  adapter->DrmLeafPoolCount,
                                  NULL);
    }
    ExReleaseFastMutex(&adapter->DrmBridgeLock);

    /* Acquire UEFI GOP / Apple DCP boot framebuffer ownership with Non-POST ACPI fallback.
     * On ARM64 ACPI devices where UEFI GOP is not linked as the POST device of ACPI\APG0xxxx,
     * DxgkCbAcquirePostDisplayOwnership fails or returns Width == 0. Never fail StartDevice
     * with Code 43: fall back cleanly to EL2 control block / default M2 Retina panel geometry
     * (2560x1664x32 stride 10240, or dynamic 2880x1864 on 15" J415) with SupportNonVGA = TRUE. */
    RtlZeroMemory(&adapter->PostDisplayInfo, sizeof(adapter->PostDisplayInfo));
    adapter->PostDisplayInfo.TargetId = D3DDDI_ID_UNINITIALIZED;

    status = STATUS_NOT_SUPPORTED;
    if (adapter->DxgkInterface.DxgkCbAcquirePostDisplayOwnership != NULL) {
        status = adapter->DxgkInterface.DxgkCbAcquirePostDisplayOwnership(
            adapter->DxgkInterface.DeviceHandle, &adapter->PostDisplayInfo);
    }
    if (NT_SUCCESS(status)) {
        adapter->StartFlags |= AGX_START_FLAG_POST_CALL_OK;
    }

    if (NT_SUCCESS(status) &&
        adapter->PostDisplayInfo.Width > 0u &&
        adapter->PostDisplayInfo.Height > 0u &&
        (adapter->PostDisplayInfo.Pitch & 3u) == 0u &&
        (ULONGLONG)adapter->PostDisplayInfo.Pitch >=
            (ULONGLONG)adapter->PostDisplayInfo.Width * 4ULL) {
        adapter->PostDisplayAcquired = TRUE;
        adapter->StartFlags |= AGX_START_FLAG_POST_ACQUIRED;
        if (adapter->PostDisplayInfo.ColorFormat == D3DDDIFMT_UNKNOWN) {
            adapter->PostDisplayInfo.ColorFormat = D3DDDIFMT_X8R8G8B8;
        }
        adapter->PostDisplayInfo.TargetId = AGX_KMDOD_PANEL_CHILD_UID;

        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleAgx: POST display acquired (%ux%u pitch=%u fmt=%u pa=0x%llx)\n",
                   adapter->PostDisplayInfo.Width,
                   adapter->PostDisplayInfo.Height,
                   adapter->PostDisplayInfo.Pitch,
                   (ULONG)adapter->PostDisplayInfo.ColorFormat,
                   (ULONGLONG)adapter->PostDisplayInfo.PhysicAddress.QuadPart);

        status = AgxMapPanelFramebuffer(adapter);
        if (!NT_SUCCESS(status)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleAgx: POST framebuffer map failed (status=0x%08X); continuing without direct scanout\n",
                       (ULONG)status);
            adapter->PanelSurface.base         = NULL;
            adapter->PanelSurface.width        = adapter->PostDisplayInfo.Width;
            adapter->PanelSurface.height       = adapter->PostDisplayInfo.Height;
            adapter->PanelSurface.stride_bytes = adapter->PostDisplayInfo.Pitch;
            adapter->PanelSurface.format       = adapter->PanelFormat;
        }
    } else {
        const NTSTATUS acquireStatus = status;
        ULONG     fbW      = AGX_PANEL_DEFAULT_WIDTH;
        ULONG     fbH      = AGX_PANEL_DEFAULT_HEIGHT;
        ULONG     fbStride = AGX_PANEL_DEFAULT_STRIDE;
        ULONGLONG fbPa     = 0ULL;
        PCSTR     fbSource = "default-m2-panel";

        adapter->PostDisplayAcquired = FALSE;

        /* 1. Try live GOP/shadow framebuffer geometry from EL2 control page @ 0xF4008000 */
        if (adapter->BlMmioValid && adapter->BlMmioVa != NULL) {
            const ULONG el2W = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_FB_WIDTH));
            const ULONG el2H = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_FB_HEIGHT));
            const ULONG el2S = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_FB_STRIDE));
            const ULONG el2PaLo = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_FB_PA_LO));
            const ULONG el2PaHi = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_FB_PA_HI));
            const ULONGLONG el2Pa =
                ((ULONGLONG)el2PaHi << 32) | (ULONGLONG)el2PaLo;

            if (el2W >= 640u && el2W <= 4095u &&
                el2H >= 480u && el2H <= 4095u &&
                (el2S & 3u) == 0u &&
                (ULONGLONG)el2S >= (ULONGLONG)el2W * 4ULL) {
                fbW      = el2W;
                fbH      = el2H;
                fbStride = el2S;
                fbPa     = el2Pa;
                fbSource = "el2-control-block";
                adapter->StartFlags |= AGX_START_FLAG_EL2_FB_GEOM;
            }
        }

        /* 2. Optional registry geometry override (e.g., 2880x1864 on 15" J415) */
        ULONG regW = 0u, regH = 0u, regS = 0u;
        if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                            L"FallbackWidth", &regW) &&
            AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                            L"FallbackHeight", &regH) &&
            regW >= 640u && regW <= 4095u &&
            regH >= 480u && regH <= 4095u) {
            fbW = regW;
            fbH = regH;
            if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                                L"FallbackStride", &regS) &&
                (regS & 3u) == 0u &&
                (ULONGLONG)regS >= (ULONGLONG)fbW * 4ULL) {
                fbStride = regS;
            } else {
                fbStride = fbW * 4u;
            }
            fbSource = "registry-override";
            adapter->StartFlags |= AGX_START_FLAG_REG_FB_GEOM;
        }

        adapter->PostDisplayInfo.Width                  = fbW;
        adapter->PostDisplayInfo.Height                 = fbH;
        adapter->PostDisplayInfo.Pitch                  = fbStride;
        adapter->PostDisplayInfo.ColorFormat            = D3DDDIFMT_X8R8G8B8;
        adapter->PostDisplayInfo.PhysicAddress.QuadPart = (LONGLONG)fbPa;
        adapter->PostDisplayInfo.TargetId               = AGX_KMDOD_PANEL_CHILD_UID;
        adapter->PostDisplayInfo.AcpiId                 = 0u;

        adapter->PanelSurface.base         = NULL;
        adapter->PanelSurface.width        = fbW;
        adapter->PanelSurface.height       = fbH;
        adapter->PanelSurface.stride_bytes = fbStride;
        adapter->PanelSurface.format       = adapter->PanelFormat;

        if (fbPa != 0ULL) {
            NTSTATUS mapStatus = AgxMapPanelFramebuffer(adapter);
            if (!NT_SUCCESS(mapStatus)) {
                DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                           "AppleAgx: Non-POST fallback FB map failed (pa=0x%llx status=0x%08X); virtual scanout active\n",
                           fbPa, (ULONG)mapStatus);
            }
        }

        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAgx: Non-POST ACPI fallback [%s] (%ux%u stride=%u pa=0x%llx, acquireStatus=0x%08X, SupportNonVGA=TRUE)\n",
                   fbSource, fbW, fbH, fbStride, fbPa, (ULONG)acquireStatus);
    }

    /* Synthesize checksum-verified 128-byte EDID v1.4 matching active Retina panel geometry */
    adapter->EdidValid = agx_edid_build_retina(
        adapter->PanelSurface.width,
        adapter->PanelSurface.height,
        AGX_PANEL_DEFAULT_HZ,
        adapter->PanelEdid) ? TRUE : FALSE;

    adapter->ActiveSrcWidth  = adapter->PanelSurface.width;
    adapter->ActiveSrcHeight = adapter->PanelSurface.height;
    adapter->ActiveScaling   = D3DKMDT_VPPS_IDENTITY;
    adapter->ActiveRotation  = D3DKMDT_VPPR_IDENTITY;
    adapter->VidPnActive     = TRUE;

    /* Initialize DirectFlip / ProMotion VRR swapchain & WDDM controller */
    agx_df_panel_config_t panelCfg;
    RtlZeroMemory(&panelCfg, sizeof(panelCfg));
    panelCfg.width              = adapter->PanelSurface.width;
    panelCfg.height             = adapter->PanelSurface.height;
    panelCfg.stride_bytes       = adapter->PanelSurface.stride_bytes;
    panelCfg.native_format      = adapter->PanelFormat;
    panelCfg.min_refresh_hz     = AGX_DF_PROMOTION_MIN_HZ;
    panelCfg.max_refresh_hz     = agx_hw_profile_has_cap(adapter->HwProfile,
                                                         AGX_CAP_PROMOTION_120HZ)
                                      ? AGX_DF_PROMOTION_MAX_HZ
                                      : 60u;
    panelCfg.initial_refresh_hz = adapter->TargetRefreshHz;
    panelCfg.vrr_enabled        = agx_hw_profile_has_cap(adapter->HwProfile,
                                                         AGX_CAP_PROMOTION_120HZ);
    panelCfg.tearing_supported  = true;
    panelCfg.directflip_enabled = (adapter->EnableDirectFlip != FALSE);
    panelCfg.required_pa_align  = AGX_DF_DEFAULT_PA_ALIGN;
    panelCfg.fallback_panel_dst = adapter->PanelSurface;

    (void)agx_df_swapchain_init(&adapter->DirectFlip, adapter->HwProfile,
                                &panelCfg, NULL, AGX_DF_TRIPLE_BUFFERS);
    (void)agx_wddm_ctrl_init(&adapter->WddmCtrl,
                             adapter->HwProfile,
                             &adapter->PowerGov,
                             &adapter->FwQueueMgr,
                             &adapter->DirectFlip,
                             adapter->PanelSurface.width,
                             adapter->PanelSurface.height,
                             adapter->TargetRefreshHz,
                             AgxQueryNowNs(adapter));

    /* Sync initial display brightness from persistent EL2 MMIO (+0x00) if mapped */
    if (adapter->BlMmioValid && adapter->BlMmioVa != NULL) {
        const ULONG initBl = READ_REGISTER_ULONG(
            (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_DISPLAY));
        if (initBl <= AGX_BRIGHTNESS_MAX_LEVEL) {
            adapter->WddmCtrl.brightness.current_level = (uint8_t)initBl;
            adapter->WddmCtrl.brightness.current_pwm_duty =
                agx_wddm_brightness_to_pwm((uint8_t)initBl);
        }
    }
    adapter->CurrentBrightnessMillinits =
        agx_wddm_brightness_pct_to_millinits(adapter->WddmCtrl.brightness.current_level);

    adapter->TargetVisible[AGX_TARGET_INTERNAL_EDP] = TRUE;
    adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP]  = FALSE;
    adapter->SourceVisible = TRUE;
    adapter->Started       = TRUE;

    if (adapter->PanelVirtBase != NULL) {
        adapter->StartFlags |= AGX_START_FLAG_FB_MAPPED;
    }
    if (adapter->EdidValid) {
        adapter->StartFlags |= AGX_START_FLAG_EDID_VALID;
    }
    adapter->StartFlags |= AGX_START_FLAG_STARTED;
    AgxDiagFlushStartSummary(adapter);

    *NumberOfVideoPresentSources = AGX_KMDOD_MAX_VIEWS;
    *NumberOfChildren            = AGX_KMDOD_MAX_CHILDREN;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodStopDevice(_In_ PVOID MiniportDeviceContext)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter != NULL) {
        AgxDiagFlushCounters(adapter, AGX_DDI_STOP_DEVICE);
        adapter->Started             = FALSE;
        adapter->VidPnActive         = FALSE;
        adapter->EdidValid           = FALSE;
        adapter->SystemDisplayActive = FALSE;
        adapter->SourceVisible       = FALSE;
        adapter->TargetVisible[AGX_TARGET_INTERNAL_EDP] = FALSE;
        adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP]  = FALSE;
        AgxKmdodDisarmVsyncTimer(adapter, TRUE);
        ExAcquireFastMutex(&adapter->DrmBridgeLock);
        agx_drm_bridge_shutdown(&adapter->DrmBridge);
        ExReleaseFastMutex(&adapter->DrmBridgeLock);
        if (adapter->WddmCtrl.initialized) {
            (void)agx_wddm_set_power_state(&adapter->WddmCtrl, false,
                                           AgxQueryNowMs(adapter),
                                           AgxQueryNowNs(adapter));
        }
        AgxUnmapEl2BlMmio(adapter);
        AgxUnmapPanelFramebuffer(adapter);
    }
    return STATUS_SUCCESS;
}

VOID APIENTRY AgxKmdodResetDevice(_In_ PVOID MiniportDeviceContext)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter != NULL && adapter->WddmCtrl.initialized) {
        const uint64_t nowMs = AgxQueryNowMs(adapter);
        const uint64_t nowNs = AgxQueryNowNs(adapter);
        (void)agx_wddm_reset_from_timeout(&adapter->WddmCtrl, nowMs, true,
                                          NULL, 0u, NULL);
        (void)agx_wddm_restart_from_timeout(&adapter->WddmCtrl, nowMs, nowNs);
    }
}

NTSTATUS APIENTRY AgxKmdodDispatchIoRequest(
    _In_ PVOID                 MiniportDeviceContext,
    _In_ ULONG                 VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_IMPLEMENTED;
}

BOOLEAN APIENTRY AgxKmdodInterruptRoutine(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG MessageNumber)
{
    UNREFERENCED_PARAMETER(MessageNumber);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    /* Without hardware Apple DCP VSync IRQ routing, never claim IRQ 714 (AGX GPU)
     * or emit CRTC_VSYNC on a KMDOD. */
    if (adapter == NULL || !adapter->Started || !adapter->HasHardwareVsyncIrq ||
        !adapter->WddmCtrl.initialized || !adapter->WddmCtrl.vsync.enabled) {
        return FALSE;
    }

    const uint64_t nowNs = AgxQueryNowNs(adapter);
    if (agx_wddm_process_vsync_irq(&adapter->WddmCtrl, nowNs,
                                   adapter->FwQueueMgr.completed_wddm_fence,
                                   NULL)) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA notify;
        RtlZeroMemory(&notify, sizeof(notify));
        notify.InterruptType                  = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
        notify.DisplayOnlyVsync.VidPnTargetId = AGX_KMDOD_PANEL_CHILD_UID;
        if (adapter->DxgkInterface.DxgkCbNotifyInterrupt != NULL) {
            adapter->DxgkInterface.DxgkCbNotifyInterrupt(
                adapter->DxgkInterface.DeviceHandle, &notify);
        }

        InterlockedExchange(&adapter->PendingVsyncDpc, 1);
        if (adapter->DxgkInterface.DxgkCbQueueDpc != NULL) {
            adapter->DxgkInterface.DxgkCbQueueDpc(adapter->DxgkInterface.DeviceHandle);
        }
        return TRUE;
    }
    return FALSE;
}

VOID APIENTRY AgxKmdodDpcRoutine(_In_ PVOID MiniportDeviceContext)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || !adapter->Started) {
        return;
    }

    if (adapter->FwQueueMgr.initialized) {
        (void)agx_fw_poll_completions(&adapter->FwQueueMgr, NULL, 0u);
    }

    if (InterlockedExchange(&adapter->VsyncTimerSyncPending, 0) != 0) {
        AgxKmdodSyncVsyncTimer(adapter);
    }

    if (InterlockedExchange(&adapter->PendingVsyncDpc, 0) != 0) {
        if (adapter->DxgkInterface.DxgkCbNotifyDpc != NULL) {
            adapter->DxgkInterface.DxgkCbNotifyDpc(adapter->DxgkInterface.DeviceHandle);
        }
    }
}

NTSTATUS APIENTRY AgxKmdodQueryChildRelations(
    _In_  PVOID                 MiniportDeviceContext,
    _Out_writes_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_  ULONG                 ChildRelationsSize)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (ChildRelations == NULL ||
        ChildRelationsSize < (AGX_KMDOD_MAX_CHILDREN + 1u) * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_CHILD_RELATIONS, STATUS_BUFFER_TOO_SMALL);
        return STATUS_BUFFER_TOO_SMALL;
    }

    /* Zero full buffer so the trailing sentinel DXGK_CHILD_DESCRIPTOR stays zeroed */
    RtlZeroMemory(ChildRelations, ChildRelationsSize);

    /* Target 0: Built-in Apple DCP Retina eDP panel (single-target KMDOD contract;
     * External DP Target #1 stays unexposed until it has a real backing surface & EDID). */
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
        D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
        D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].AcpiUid  = 0u;
    ChildRelations[0].ChildUid = AGX_KMDOD_PANEL_CHILD_UID;
    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_CHILD_RELATIONS);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodQueryChildStatus(
    _In_    PVOID              MiniportDeviceContext,
    _Inout_ PDXGK_CHILD_STATUS ChildStatus,
    _In_    BOOLEAN            NonDestructiveOnly)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(NonDestructiveOnly);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (ChildStatus == NULL) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_CHILD_STATUS, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_CHILD_STATUS);

    if (ChildStatus->ChildUid == AGX_KMDOD_PANEL_CHILD_UID) {
        switch (ChildStatus->Type) {
            case StatusConnection:
                ChildStatus->HotPlug.Connected =
                    (adapter != NULL && adapter->Started) ? TRUE : FALSE;
                return STATUS_SUCCESS;
            case StatusRotation:
                ChildStatus->Rotation.Angle = 0u;
                return STATUS_SUCCESS;
            default:
                return STATUS_NOT_SUPPORTED;
        }
    }

    AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_CHILD_STATUS, STATUS_INVALID_PARAMETER);
    return STATUS_INVALID_PARAMETER;
}

NTSTATUS APIENTRY AgxKmdodQueryDeviceDescriptor(
    _In_    PVOID                   MiniportDeviceContext,
    _In_    ULONG                   ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || DeviceDescriptor == NULL ||
        DeviceDescriptor->DescriptorBuffer == NULL) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_DEVICE_DESC, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_DEVICE_DESC, STATUS_UNSUCCESSFUL);
        return STATUS_UNSUCCESSFUL;
    }
    if (ChildUid != AGX_KMDOD_PANEL_CHILD_UID || !adapter->EdidValid) {
        return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_DEVICE_DESC);

    /* Base 128-byte EDID v1.4 block (2560x1664 294x191mm / 2880x1864 330x214mm);
     * handle any valid offset < 128 matching viogpudo / WDK contract. */
    if (DeviceDescriptor->DescriptorOffset < AGX_EDID_BLOCK_SIZE) {
        const ULONG avail   = AGX_EDID_BLOCK_SIZE - DeviceDescriptor->DescriptorOffset;
        const ULONG copyLen =
            (DeviceDescriptor->DescriptorLength < avail)
                ? DeviceDescriptor->DescriptorLength
                : avail;
        RtlCopyMemory(DeviceDescriptor->DescriptorBuffer,
                      adapter->PanelEdid + DeviceDescriptor->DescriptorOffset,
                      copyLen);
        DeviceDescriptor->DescriptorLength = copyLen;
        return STATUS_SUCCESS;
    }

    return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
}

NTSTATUS APIENTRY AgxKmdodSetPowerState(
    _In_ PVOID              MiniportDeviceContext,
    _In_ ULONG              HardwareUid,
    _In_ DEVICE_POWER_STATE DevicePowerState,
    _In_ POWER_ACTION       ActionType)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(ActionType);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Match WDK bdd_ddi.cxx:191: SetPowerState may be invoked when driver is not started */
    if (!adapter->Started) {
        return STATUS_SUCCESS;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_SET_POWER_STATE);

    if (HardwareUid == DISPLAY_ADAPTER_HW_ID) {
        const BOOLEAN enterD0 = (DevicePowerState == PowerDeviceD0) ? TRUE : FALSE;
        const DEVICE_POWER_STATE prevState = adapter->PowerState;
        if (!enterD0) {
            AgxKmdodDisarmVsyncTimer(adapter, TRUE);
            /* Synchronize with in-flight DxgkDdiEscape calls before powering down to D3 */
            ExAcquireFastMutex(&adapter->DrmBridgeLock);
            adapter->PowerState = DevicePowerState;
            ExReleaseFastMutex(&adapter->DrmBridgeLock);
        }

        if (adapter->WddmCtrl.initialized) {
            (void)agx_wddm_set_power_state(&adapter->WddmCtrl,
                                           enterD0 != FALSE,
                                           AgxQueryNowMs(adapter),
                                           AgxQueryNowNs(adapter));
        }

        /* Per WDDM spec: when returning from D3, visibility resets to FALSE until DWM commits */
        if (enterD0 && prevState == PowerDeviceD3) {
            adapter->SourceVisible = FALSE;
            adapter->TargetVisible[AGX_TARGET_INTERNAL_EDP] = FALSE;
            adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP]  = FALSE;
        } else if (!enterD0) {
            adapter->SourceVisible = FALSE;
            adapter->TargetVisible[AGX_TARGET_INTERNAL_EDP] = FALSE;
            adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP]  = FALSE;
        }

        if (enterD0) {
            ExAcquireFastMutex(&adapter->DrmBridgeLock);
            adapter->PowerState = DevicePowerState;
            ExReleaseFastMutex(&adapter->DrmBridgeLock);
            AgxKmdodSyncVsyncTimer(adapter);
        }
    } else if (HardwareUid == AGX_KMDOD_PANEL_CHILD_UID) {
        if (DevicePowerState != PowerDeviceD0) {
            adapter->SourceVisible = FALSE;
            adapter->TargetVisible[AGX_TARGET_INTERNAL_EDP] = FALSE;
        }
    } else if (HardwareUid == AGX_KMDOD_EXTDP_CHILD_UID) {
        if (DevicePowerState != PowerDeviceD0) {
            adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP] = FALSE;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodQueryInterface(
    _In_ PVOID            MiniportDeviceContext,
    _In_ PQUERY_INTERFACE QueryInterface)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || QueryInterface == NULL ||
        QueryInterface->InterfaceType == NULL ||
        QueryInterface->Interface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_INTERFACE);

    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_DEVINTERFACE_BRIGHTNESS,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Size < sizeof(DXGK_BRIGHTNESS_INTERFACE)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (QueryInterface->Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_1) {
            return STATUS_NOT_SUPPORTED;
        }

        PDXGK_BRIGHTNESS_INTERFACE bi =
            (PDXGK_BRIGHTNESS_INTERFACE)QueryInterface->Interface;
        bi->Size                  = sizeof(DXGK_BRIGHTNESS_INTERFACE);
        bi->Version               = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
        bi->Context               = adapter;
        bi->InterfaceReference    = AgxBrightnessInterfaceReference;
        bi->InterfaceDereference  = AgxBrightnessInterfaceDereference;
        bi->GetPossibleBrightness = AgxDdiGetPossibleBrightness;
        bi->SetBrightness         = AgxDdiSetBrightness;
        bi->GetBrightness         = AgxDdiGetBrightness;
        AgxBrightnessInterfaceReference(adapter);
        return STATUS_SUCCESS;
    }

    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_DEVINTERFACE_BRIGHTNESS_2,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Size < sizeof(DXGK_BRIGHTNESS_INTERFACE_2)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (QueryInterface->Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_2) {
            return STATUS_NOT_SUPPORTED;
        }

        PDXGK_BRIGHTNESS_INTERFACE_2 bi2 =
            (PDXGK_BRIGHTNESS_INTERFACE_2)QueryInterface->Interface;
        bi2->Size                     = sizeof(DXGK_BRIGHTNESS_INTERFACE_2);
        bi2->Version                  = DXGK_BRIGHTNESS_INTERFACE_VERSION_2;
        bi2->Context                  = adapter;
        bi2->InterfaceReference       = AgxBrightnessInterfaceReference;
        bi2->InterfaceDereference     = AgxBrightnessInterfaceDereference;
        bi2->GetPossibleBrightness    = AgxDdiGetPossibleBrightness;
        bi2->SetBrightness            = AgxDdiSetBrightness;
        bi2->GetBrightness            = AgxDdiGetBrightness;
        bi2->GetBrightnessCaps        = AgxDdiGetBrightnessCaps;
        bi2->SetBrightnessState       = AgxDdiSetBrightnessState;
        bi2->SetBacklightOptimization = AgxDdiSetBacklightOptimization;
        bi2->GetBacklightReduction    = AgxDdiGetBacklightReduction;
        AgxBrightnessInterfaceReference(adapter);
        return STATUS_SUCCESS;
    }

    /* Strictly WDDM 1.2 (WIN8) KMDOD: do NOT expose WDDM 2.4+ BRIGHTNESS_3 here;
     * monitor.sys cleanly binds to WDDM 1.2 BRIGHTNESS_2 / v1 above. */
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY AgxKmdodQueryAdapterInfo(
    _In_ CONST HANDLE                    hAdapter,
    _In_ CONST DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pQueryAdapterInfo == NULL ||
        pQueryAdapterInfo->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_ADAPTER_INFO);

    switch (pQueryAdapterInfo->Type) {
        case DXGKQAITYPE_DRIVERCAPS: {
            if (adapter->HwProfile == NULL) {
                AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_ADAPTER_INFO, STATUS_DEVICE_NOT_READY);
                return STATUS_DEVICE_NOT_READY;
            }
            /* Note: When compiled with WDK 10.0.28000 (WDDM 3.2 headers) while registering
             * DXGKDDI_INTERFACE_VERSION_WIN8 (WDDM 1.2 KMDOD), dxgkrnl passes the smaller
             * WDDM 1.2 DXGK_DRIVERCAPS buffer. Never reject OutputDataSize < WDDM 3.2
             * sizeof(DXGK_DRIVERCAPS) or zero past OutputDataSize! */
            const SIZE_T outSz = (SIZE_T)pQueryAdapterInfo->OutputDataSize;
            if (outSz < sizeof(PHYSICAL_ADDRESS)) {
                AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_ADAPTER_INFO, STATUS_BUFFER_TOO_SMALL);
                return STATUS_BUFFER_TOO_SMALL;
            }
            DXGK_DRIVERCAPS *caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;
            RtlZeroMemory(caps, outSz);
            caps->HighestAcceptableAddress.QuadPart = -1;
            if (outSz >= FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion) + sizeof(caps->WDDMVersion)) {
                caps->WDDMVersion = DXGKDDI_WDDMv1_2;
            }
            if (outSz >= FIELD_OFFSET(DXGK_DRIVERCAPS, SupportNonVGA) + sizeof(caps->SupportNonVGA)) {
                caps->SupportNonVGA = TRUE;
            }
            if (outSz >= FIELD_OFFSET(DXGK_DRIVERCAPS, SupportSmoothRotation) +
                             sizeof(caps->SupportSmoothRotation)) {
                /* Match WDK bdd.cxx:297 & viogpudo.cpp:488 (mandatory starting Win8 KMDOD) */
                caps->SupportSmoothRotation = TRUE;
            }
            return STATUS_SUCCESS;
        }
        case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION: {
            if (pQueryAdapterInfo->OutputDataSize < sizeof(UINT)) {
                AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_ADAPTER_INFO, STATUS_BUFFER_TOO_SMALL);
                return STATUS_BUFFER_TOO_SMALL;
            }
            DXGK_DISPLAY_DRIVERCAPS_EXTENSION *ext =
                (DXGK_DISPLAY_DRIVERCAPS_EXTENSION *)pQueryAdapterInfo->pOutputData;
            RtlZeroMemory(ext, pQueryAdapterInfo->OutputDataSize);
            ext->VirtualModeSupport = 1u;
            return STATUS_SUCCESS;
        }
        default:
            /* KMDOD WDDM 1.2 does not claim WDDM 3.0 via DXGKQAITYPE_WDDMDEVICECAPS */
            return STATUS_NOT_SUPPORTED;
    }
}

NTSTATUS APIENTRY AgxKmdodSetPointerPosition(
    _In_ CONST HANDLE                      hAdapter,
    _In_ CONST DXGKARG_SETPOINTERPOSITION *pSetPointerPosition)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerPosition);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodSetPointerShape(
    _In_ CONST HANDLE                   hAdapter,
    _In_ CONST DXGKARG_SETPOINTERSHAPE *pSetPointerShape)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS AgxAsiStatusToNtStatus(_In_ asi_agx_status_t Status)
{
    switch (Status) {
        case ASI_AGX_OK:                   return STATUS_SUCCESS;
        case ASI_AGX_ERR_TIMEOUT:          return STATUS_TIMEOUT;
        case ASI_AGX_ERR_BAD_MAGIC:        return STATUS_NOT_SUPPORTED;
        case ASI_AGX_ERR_UNSUPPORTED_OP:   return STATUS_NOT_SUPPORTED;
        case ASI_AGX_ERR_BUFFER_TOO_SMALL: return STATUS_BUFFER_TOO_SMALL;
        case ASI_AGX_ERR_NO_MEMORY:        return STATUS_INSUFFICIENT_RESOURCES;
        case ASI_AGX_ERR_BUSY:             return STATUS_DEVICE_BUSY;
        case ASI_AGX_ERR_PERMISSION:       return STATUS_ACCESS_DENIED;
        case ASI_AGX_ERR_HW_FAULT:         return STATUS_ADAPTER_HARDWARE_ERROR;
        default:                           return STATUS_INVALID_PARAMETER;
    }
}

NTSTATUS APIENTRY AgxKmdodEscape(
    _In_ CONST HANDLE          hAdapter,
    _In_ CONST DXGKARG_ESCAPE *pEscape)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pEscape == NULL || pEscape->pPrivateDriverData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pEscape->PrivateDriverDataSize < sizeof(asi_agx_escape_hdr_t)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    const uint64_t nowMs = AgxQueryNowMs(adapter);
    ExAcquireFastMutex(&adapter->DrmBridgeLock);
    if (!adapter->Started || adapter->PowerState != PowerDeviceD0 ||
        !adapter->DrmBridge.initialized) {
        ExReleaseFastMutex(&adapter->DrmBridgeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    const asi_agx_status_t st = agx_drm_bridge_dispatch(
        &adapter->DrmBridge,
        pEscape->pPrivateDriverData,
        pEscape->PrivateDriverDataSize,
        nowMs);
    ExReleaseFastMutex(&adapter->DrmBridgeLock);

    return AgxAsiStatusToNtStatus(st);
}

NTSTATUS APIENTRY AgxKmdodNotifyExternalDisplayHotplug(
    _In_ PVOID   MiniportDeviceContext,
    _In_ BOOLEAN Connected,
    _In_ ULONG   Width,
    _In_ ULONG   Height,
    _In_ ULONG   RefreshHz)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!agx_wddm_notify_external_display_hotplug(&adapter->WddmCtrl,
                                                  Connected != FALSE,
                                                  Width,
                                                  Height,
                                                  RefreshHz)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Disconnecting Target 1 leaves Target 0 internal panel 100% active & untouched */
    if (!Connected) {
        adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP] = FALSE;
    }

#if (AGX_KMDOD_MAX_CHILDREN > 1)
    if (adapter->Started &&
        adapter->DxgkInterface.DxgkCbIndicateChildStatus != NULL) {
        DXGK_CHILD_STATUS childStatus;
        RtlZeroMemory(&childStatus, sizeof(childStatus));
        childStatus.Type              = StatusConnection;
        childStatus.ChildUid          = AGX_KMDOD_EXTDP_CHILD_UID;
        childStatus.HotPlug.Connected = Connected;
        return adapter->DxgkInterface.DxgkCbIndicateChildStatus(
            adapter->DxgkInterface.DeviceHandle, &childStatus);
    }
#endif

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * WDDM DMM VidPn Negotiation (modeled on Microsoft WDK KMDOD bdd_dmm.cxx)
 * ========================================================================== */

typedef struct _AGX_SCALED_MODE_ENTRY {
    UINT Width;
    UINT Height;
} AGX_SCALED_MODE_ENTRY;

static const AGX_SCALED_MODE_ENTRY k_agx_scaled_modes_16_10[] = {
    { 1920u, 1200u },
    { 1680u, 1050u },
    { 1440u,  900u },
    { 1280u,  800u }
};

/* Additional standard Windows fallback source modes (Safe Mode / OOBE / WinRE, bdd_dmm.cxx) */
static const AGX_SCALED_MODE_ENTRY k_agx_fallback_source_modes[] = {
    { 1024u,  768u },
    {  800u,  600u }
};

static VOID AgxPopulateVideoSignalInfo(
    _Out_ D3DKMDT_VIDEO_SIGNAL_INFO *SignalInfo,
    _In_  UINT                       Width,
    _In_  UINT                       Height)
{
    /* Per Microsoft WDK ("Saving Energy with VSync Control", bdd_dmm.cxx, viogpudo):
     * A KMDOD with DxgkDdiControlInterrupt == NULL MUST report
     * D3DKMDT_FREQUENCY_NOTSPECIFIED for VSyncFreq, HSyncFreq, and PixelRate
     * and TotalSize == ActiveSize so dxgkrnl simulates VSync and cleanly matches
     * our EDID timings without pixel-clock rounding mismatches. */
    RtlZeroMemory(SignalInfo, sizeof(*SignalInfo));
    SignalInfo->VideoStandard         = D3DKMDT_VSS_OTHER;
    SignalInfo->TotalSize.cx          = Width;
    SignalInfo->TotalSize.cy          = Height;
    SignalInfo->ActiveSize.cx         = Width;
    SignalInfo->ActiveSize.cy         = Height;
    SignalInfo->VSyncFreq.Numerator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    SignalInfo->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    SignalInfo->HSyncFreq.Numerator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    SignalInfo->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    SignalInfo->PixelRate             = (SIZE_T)D3DKMDT_FREQUENCY_NOTSPECIFIED;
    SignalInfo->ScanLineOrdering      = D3DDDI_VSSLO_PROGRESSIVE;
}

static NTSTATUS AgxIsVidPnPathFieldsValid(_In_ CONST D3DKMDT_VIDPN_PRESENT_PATH *Path)
{
    PAGED_CODE();

    if (Path->VidPnSourceId >= AGX_KMDOD_MAX_VIEWS) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (Path->VidPnTargetId != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    if (Path->GammaRamp.Type != D3DDDI_GAMMARAMP_DEFAULT &&
        Path->GammaRamp.Type != D3DDDI_GAMMARAMP_UNINITIALIZED) {
        return STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED;
    }
    if (Path->ContentTransformation.Scaling != D3DKMDT_VPPS_IDENTITY &&
        Path->ContentTransformation.Scaling != D3DKMDT_VPPS_CENTERED &&
        Path->ContentTransformation.Scaling != D3DKMDT_VPPS_NOTSPECIFIED &&
        Path->ContentTransformation.Scaling != D3DKMDT_VPPS_UNINITIALIZED) {
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }
    if (Path->ContentTransformation.Rotation != D3DKMDT_VPPR_IDENTITY &&
        Path->ContentTransformation.Rotation != D3DKMDT_VPPR_NOTSPECIFIED &&
        Path->ContentTransformation.Rotation != D3DKMDT_VPPR_UNINITIALIZED) {
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }
    if (Path->VidPnTargetColorBasis != D3DKMDT_CB_SCRGB &&
        Path->VidPnTargetColorBasis != D3DKMDT_CB_SRGB &&
        Path->VidPnTargetColorBasis != D3DKMDT_CB_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxIsVidPnSourceModeFieldsValid(
    _In_ const AGX_KMDOD_ADAPTER        *Adapter,
    _In_ CONST D3DKMDT_VIDPN_SOURCE_MODE *SourceMode)
{
    PAGED_CODE();

    if (SourceMode->Type != D3DKMDT_RMT_GRAPHICS) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (SourceMode->Format.Graphics.ColorBasis != D3DKMDT_CB_SCRGB &&
        SourceMode->Format.Graphics.ColorBasis != D3DKMDT_CB_SRGB &&
        SourceMode->Format.Graphics.ColorBasis != D3DKMDT_CB_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (SourceMode->Format.Graphics.PixelValueAccessMode != D3DKMDT_PVAM_DIRECT) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (SourceMode->Format.Graphics.PixelFormat != D3DDDIFMT_A8R8G8B8 &&
        SourceMode->Format.Graphics.PixelFormat != D3DDDIFMT_X8R8G8B8) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (SourceMode->Format.Graphics.PrimSurfSize.cx == 0u ||
        SourceMode->Format.Graphics.PrimSurfSize.cy == 0u ||
        SourceMode->Format.Graphics.PrimSurfSize.cx > Adapter->PanelSurface.width ||
        SourceMode->Format.Graphics.PrimSurfSize.cy > Adapter->PanelSurface.height) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxAddOneSourceMode(
    _In_ CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetIf,
    _In_ D3DKMDT_HVIDPNSOURCEMODESET              hSourceModeSet,
    _In_ UINT                                     Width,
    _In_ UINT                                     Height,
    _In_ UINT                                     StrideBytes)
{
    PAGED_CODE();

    D3DKMDT_VIDPN_SOURCE_MODE *modeInfo = NULL;
    NTSTATUS status = SourceModeSetIf->pfnCreateNewModeInfo(hSourceModeSet, &modeInfo);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    modeInfo->Type                                 = D3DKMDT_RMT_GRAPHICS;
    modeInfo->Format.Graphics.PrimSurfSize.cx      = Width;
    modeInfo->Format.Graphics.PrimSurfSize.cy      = Height;
    modeInfo->Format.Graphics.VisibleRegionSize.cx = Width;
    modeInfo->Format.Graphics.VisibleRegionSize.cy = Height;
    modeInfo->Format.Graphics.Stride               = StrideBytes;
    modeInfo->Format.Graphics.PixelFormat          = D3DDDIFMT_A8R8G8B8;
    modeInfo->Format.Graphics.ColorBasis           = D3DKMDT_CB_SCRGB;
    modeInfo->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    status = SourceModeSetIf->pfnAddMode(hSourceModeSet, modeInfo);
    if (!NT_SUCCESS(status)) {
        (void)SourceModeSetIf->pfnReleaseModeInfo(hSourceModeSet, modeInfo);
        if (status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            return STATUS_SUCCESS;
        }
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxPopulateSourceModeSet(
    _In_ const AGX_KMDOD_ADAPTER                 *Adapter,
    _In_ CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetIf,
    _In_ D3DKMDT_HVIDPNSOURCEMODESET              hSourceModeSet)
{
    PAGED_CODE();

    const UINT nativeW = (Adapter->PanelSurface.width > 0u)
                             ? Adapter->PanelSurface.width
                             : AGX_PANEL_DEFAULT_WIDTH;
    const UINT nativeH = (Adapter->PanelSurface.height > 0u)
                             ? Adapter->PanelSurface.height
                             : AGX_PANEL_DEFAULT_HEIGHT;
    const UINT nativeStride = (Adapter->PanelSurface.stride_bytes >= nativeW * 4u)
                                  ? Adapter->PanelSurface.stride_bytes
                                  : (nativeW * 4u);

    NTSTATUS status = AgxAddOneSourceMode(
        SourceModeSetIf, hSourceModeSet, nativeW, nativeH, nativeStride);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    const UINT modeCount = (UINT)(sizeof(k_agx_scaled_modes_16_10) /
                                  sizeof(k_agx_scaled_modes_16_10[0]));
    for (UINT i = 0u; i < modeCount; ++i) {
        const UINT w = k_agx_scaled_modes_16_10[i].Width;
        const UINT h = k_agx_scaled_modes_16_10[i].Height;
        if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
            status = AgxAddOneSourceMode(SourceModeSetIf, hSourceModeSet, w, h, w * 4u);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }

    const UINT fbModeCount = (UINT)(sizeof(k_agx_fallback_source_modes) /
                                    sizeof(k_agx_fallback_source_modes[0]));
    for (UINT i = 0u; i < fbModeCount; ++i) {
        const UINT w = k_agx_fallback_source_modes[i].Width;
        const UINT h = k_agx_fallback_source_modes[i].Height;
        if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
            status = AgxAddOneSourceMode(SourceModeSetIf, hSourceModeSet, w, h, w * 4u);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxAddOneTargetMode(
    _In_ CONST DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetIf,
    _In_ D3DKMDT_HVIDPNTARGETMODESET              hTargetModeSet,
    _In_ UINT                                     Width,
    _In_ UINT                                     Height,
    _In_ BOOLEAN                                  Preferred)
{
    PAGED_CODE();

    D3DKMDT_VIDPN_TARGET_MODE *modeInfo = NULL;
    NTSTATUS status = TargetModeSetIf->pfnCreateNewModeInfo(hTargetModeSet, &modeInfo);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    AgxPopulateVideoSignalInfo(&modeInfo->VideoSignalInfo, Width, Height);
    modeInfo->Preference = Preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;

    status = TargetModeSetIf->pfnAddMode(hTargetModeSet, modeInfo);
    if (!NT_SUCCESS(status)) {
        (void)TargetModeSetIf->pfnReleaseModeInfo(hTargetModeSet, modeInfo);
        if (status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            return STATUS_SUCCESS;
        }
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxPopulateTargetModeSet(
    _In_     const AGX_KMDOD_ADAPTER                 *Adapter,
    _In_     CONST DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetIf,
    _In_     D3DKMDT_HVIDPNTARGETMODESET              hTargetModeSet,
    _In_opt_ CONST D3DKMDT_VIDPN_SOURCE_MODE         *PinnedSourceMode)
{
    PAGED_CODE();

    const UINT nativeW = (Adapter->PanelSurface.width > 0u)
                             ? Adapter->PanelSurface.width
                             : AGX_PANEL_DEFAULT_WIDTH;
    const UINT nativeH = (Adapter->PanelSurface.height > 0u)
                             ? Adapter->PanelSurface.height
                             : AGX_PANEL_DEFAULT_HEIGHT;
    const UINT minW = (PinnedSourceMode != NULL && PinnedSourceMode->Type == D3DKMDT_RMT_GRAPHICS)
                          ? PinnedSourceMode->Format.Graphics.PrimSurfSize.cx
                          : 0u;
    const UINT minH = (PinnedSourceMode != NULL && PinnedSourceMode->Type == D3DKMDT_RMT_GRAPHICS)
                          ? PinnedSourceMode->Format.Graphics.PrimSurfSize.cy
                          : 0u;

    NTSTATUS status = AgxAddOneTargetMode(
        TargetModeSetIf, hTargetModeSet, nativeW, nativeH, TRUE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    const UINT modeCount = (UINT)(sizeof(k_agx_scaled_modes_16_10) /
                                  sizeof(k_agx_scaled_modes_16_10[0]));
    for (UINT i = 0u; i < modeCount; ++i) {
        const UINT w = k_agx_scaled_modes_16_10[i].Width;
        const UINT h = k_agx_scaled_modes_16_10[i].Height;
        if (w <= nativeW && h <= nativeH &&
            w >= minW && h >= minH &&
            (w != nativeW || h != nativeH)) {
            status = AgxAddOneTargetMode(
                TargetModeSetIf, hTargetModeSet, w, h, FALSE);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxAddOneMonitorMode(
    _In_ CONST DXGKARG_RECOMMENDMONITORMODES *RecommendMonitorModes,
    _In_ UINT                                 Width,
    _In_ UINT                                 Height,
    _In_ BOOLEAN                              Preferred)
{
    PAGED_CODE();

    D3DKMDT_MONITOR_SOURCE_MODE *monMode = NULL;
    NTSTATUS status =
        RecommendMonitorModes->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(
            RecommendMonitorModes->hMonitorSourceModeSet, &monMode);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    AgxPopulateVideoSignalInfo(&monMode->VideoSignalInfo, Width, Height);
    monMode->Origin                                = D3DKMDT_MCO_DRIVER;
    monMode->Preference                            = Preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
    monMode->ColorBasis                            = D3DKMDT_CB_SRGB;
    monMode->ColorCoeffDynamicRanges.FirstChannel  = 8u;
    monMode->ColorCoeffDynamicRanges.SecondChannel = 8u;
    monMode->ColorCoeffDynamicRanges.ThirdChannel  = 8u;
    monMode->ColorCoeffDynamicRanges.FourthChannel = 8u;

    status = RecommendMonitorModes->pMonitorSourceModeSetInterface->pfnAddMode(
        RecommendMonitorModes->hMonitorSourceModeSet, monMode);
    if (!NT_SUCCESS(status)) {
        (void)RecommendMonitorModes->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(
            RecommendMonitorModes->hMonitorSourceModeSet, monMode);
        if (status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            return STATUS_SUCCESS;
        }
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodIsSupportedVidPn(
    _In_    CONST HANDLE              hAdapter,
    _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pIsSupportedVidPn == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, STATUS_UNSUCCESSFUL);
        return STATUS_UNSUCCESSFUL;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_IS_SUPPORTED_VIDPN);

    if (pIsSupportedVidPn->hDesiredVidPn == 0) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }

    pIsSupportedVidPn->IsVidPnSupported = FALSE;

    CONST DXGK_VIDPN_INTERFACE *pVidPnInterface = NULL;
    NTSTATUS status = adapter->DxgkInterface.DxgkCbQueryVidPnInterface(
        pIsSupportedVidPn->hDesiredVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &pVidPnInterface);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
        return status;
    }

    D3DKMDT_HVIDPNTOPOLOGY hVidPnTopology = 0;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE *pVidPnTopologyInterface = NULL;
    status = pVidPnInterface->pfnGetTopology(
        pIsSupportedVidPn->hDesiredVidPn, &hVidPnTopology, &pVidPnTopologyInterface);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
        return status;
    }

    SIZE_T numPaths = 0u;
    status = pVidPnTopologyInterface->pfnGetNumPaths(hVidPnTopology, &numPaths);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
        return status;
    }
    if (numPaths == 0u) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (numPaths > AGX_KMDOD_MAX_CHILDREN) {
        return STATUS_SUCCESS;
    }

    /* Validate single-source (0 -> 0) topology cleanly */
    SIZE_T numPathsFromSrc = 0u;
    status = pVidPnTopologyInterface->pfnGetNumPathsFromSource(
        hVidPnTopology, AGX_TARGET_INTERNAL_EDP, &numPathsFromSrc);
    if (status == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
        return status;
    }
    if (numPathsFromSrc != 1u) {
        return STATUS_SUCCESS;
    }

    D3DDDI_VIDEO_PRESENT_TARGET_ID targetId = D3DDDI_ID_UNINITIALIZED;
    status = pVidPnTopologyInterface->pfnEnumPathTargetsFromSource(
        hVidPnTopology, AGX_TARGET_INTERNAL_EDP, 0u, &targetId);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
        return status;
    }
    if (targetId != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_SUCCESS;
    }

    pIsSupportedVidPn->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodRecommendFunctionalVidPn(
    _In_ CONST HANDLE                            hAdapter,
    _In_ CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN *pRecommendFunctionalVidPn)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(pRecommendFunctionalVidPn);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    AgxDiagTraceDdi(adapter, AGX_DDI_RECOMMEND_FUNC_VIDPN);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

NTSTATUS APIENTRY AgxKmdodEnumVidPnCofuncModality(
    _In_ CONST HANDLE                           hAdapter,
    _In_ CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY *pEnumCofuncModality)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pEnumCofuncModality == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started) {
        AgxDiagRecordFailure(adapter, AGX_DDI_ENUM_COFUNC_MODALITY, STATUS_UNSUCCESSFUL);
        return STATUS_UNSUCCESSFUL;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_ENUM_COFUNC_MODALITY);

    D3DKMDT_HVIDPNTOPOLOGY                   hVidPnTopology = 0;
    D3DKMDT_HVIDPNSOURCEMODESET              hVidPnSourceModeSet = 0;
    D3DKMDT_HVIDPNTARGETMODESET              hVidPnTargetModeSet = 0;
    CONST DXGK_VIDPN_INTERFACE              *pVidPnInterface = NULL;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE      *pVidPnTopologyInterface = NULL;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *pVidPnSourceModeSetInterface = NULL;
    CONST DXGK_VIDPNTARGETMODESET_INTERFACE *pVidPnTargetModeSetInterface = NULL;
    CONST D3DKMDT_VIDPN_PRESENT_PATH        *pVidPnPresentPath = NULL;
    CONST D3DKMDT_VIDPN_PRESENT_PATH        *pVidPnPresentPathTemp = NULL;
    CONST D3DKMDT_VIDPN_SOURCE_MODE         *pVidPnPinnedSourceModeInfo = NULL;
    CONST D3DKMDT_VIDPN_TARGET_MODE         *pVidPnPinnedTargetModeInfo = NULL;

    NTSTATUS status = adapter->DxgkInterface.DxgkCbQueryVidPnInterface(
        pEnumCofuncModality->hConstrainingVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &pVidPnInterface);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = pVidPnInterface->pfnGetTopology(
        pEnumCofuncModality->hConstrainingVidPn,
        &hVidPnTopology,
        &pVidPnTopologyInterface);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = pVidPnTopologyInterface->pfnAcquireFirstPathInfo(
        hVidPnTopology, &pVidPnPresentPath);
    if (status == STATUS_GRAPHICS_DATASET_IS_EMPTY ||
        status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    while (status != STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET &&
           status != STATUS_GRAPHICS_DATASET_IS_EMPTY &&
           pVidPnPresentPath != NULL) {
        /* 1. Acquire source mode set and check pinned source mode */
        status = pVidPnInterface->pfnAcquireSourceModeSet(
            pEnumCofuncModality->hConstrainingVidPn,
            pVidPnPresentPath->VidPnSourceId,
            &hVidPnSourceModeSet,
            &pVidPnSourceModeSetInterface);
        if (!NT_SUCCESS(status)) {
            break;
        }

        status = pVidPnSourceModeSetInterface->pfnAcquirePinnedModeInfo(
            hVidPnSourceModeSet, &pVidPnPinnedSourceModeInfo);
        if (!NT_SUCCESS(status)) {
            break;
        }

        /* 2. SOURCE MODES: populate when source is not the pivot and not already pinned */
        if (!(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE &&
              pEnumCofuncModality->EnumPivot.VidPnSourceId == pVidPnPresentPath->VidPnSourceId)) {
            if (pVidPnPinnedSourceModeInfo == NULL) {
                status = pVidPnInterface->pfnReleaseSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hVidPnSourceModeSet);
                if (!NT_SUCCESS(status)) {
                    break;
                }
                hVidPnSourceModeSet = 0;

                status = pVidPnInterface->pfnCreateNewSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn,
                    pVidPnPresentPath->VidPnSourceId,
                    &hVidPnSourceModeSet,
                    &pVidPnSourceModeSetInterface);
                if (!NT_SUCCESS(status)) {
                    break;
                }

                status = AgxPopulateSourceModeSet(
                    adapter, pVidPnSourceModeSetInterface, hVidPnSourceModeSet);
                if (!NT_SUCCESS(status)) {
                    break;
                }

                status = pVidPnInterface->pfnAssignSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn,
                    pVidPnPresentPath->VidPnSourceId,
                    hVidPnSourceModeSet);
                if (!NT_SUCCESS(status)) {
                    break;
                }
                hVidPnSourceModeSet = 0;
            }
        }

        /* 3. TARGET MODES: populate when target is not the pivot and not already pinned */
        if (!(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET &&
              pEnumCofuncModality->EnumPivot.VidPnTargetId == pVidPnPresentPath->VidPnTargetId)) {
            status = pVidPnInterface->pfnAcquireTargetModeSet(
                pEnumCofuncModality->hConstrainingVidPn,
                pVidPnPresentPath->VidPnTargetId,
                &hVidPnTargetModeSet,
                &pVidPnTargetModeSetInterface);
            if (!NT_SUCCESS(status)) {
                break;
            }

            status = pVidPnTargetModeSetInterface->pfnAcquirePinnedModeInfo(
                hVidPnTargetModeSet, &pVidPnPinnedTargetModeInfo);
            if (!NT_SUCCESS(status)) {
                break;
            }

            if (pVidPnPinnedTargetModeInfo == NULL) {
                status = pVidPnInterface->pfnReleaseTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hVidPnTargetModeSet);
                if (!NT_SUCCESS(status)) {
                    break;
                }
                hVidPnTargetModeSet = 0;

                status = pVidPnInterface->pfnCreateNewTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn,
                    pVidPnPresentPath->VidPnTargetId,
                    &hVidPnTargetModeSet,
                    &pVidPnTargetModeSetInterface);
                if (!NT_SUCCESS(status)) {
                    break;
                }

                status = AgxPopulateTargetModeSet(
                    adapter,
                    pVidPnTargetModeSetInterface,
                    hVidPnTargetModeSet,
                    pVidPnPinnedSourceModeInfo);
                if (!NT_SUCCESS(status)) {
                    break;
                }

                status = pVidPnInterface->pfnAssignTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn,
                    pVidPnPresentPath->VidPnTargetId,
                    hVidPnTargetModeSet);
                if (!NT_SUCCESS(status)) {
                    break;
                }
                hVidPnTargetModeSet = 0;
            } else {
                status = pVidPnTargetModeSetInterface->pfnReleaseModeInfo(
                    hVidPnTargetModeSet, pVidPnPinnedTargetModeInfo);
                pVidPnPinnedTargetModeInfo = NULL;
                if (!NT_SUCCESS(status)) {
                    break;
                }

                status = pVidPnInterface->pfnReleaseTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hVidPnTargetModeSet);
                hVidPnTargetModeSet = 0;
                if (!NT_SUCCESS(status)) {
                    break;
                }
            }
        }

        /* Release pinned source mode & source mode set before moving to path transforms */
        if (pVidPnPinnedSourceModeInfo != NULL) {
            status = pVidPnSourceModeSetInterface->pfnReleaseModeInfo(
                hVidPnSourceModeSet, pVidPnPinnedSourceModeInfo);
            pVidPnPinnedSourceModeInfo = NULL;
            if (!NT_SUCCESS(status)) {
                break;
            }
        }
        if (hVidPnSourceModeSet != 0) {
            status = pVidPnInterface->pfnReleaseSourceModeSet(
                pEnumCofuncModality->hConstrainingVidPn, hVidPnSourceModeSet);
            hVidPnSourceModeSet = 0;
            if (!NT_SUCCESS(status)) {
                break;
            }
        }

        /* 4. SCALING & ROTATION support info (Identity + Centered scaling, Identity rotation) */
        D3DKMDT_VIDPN_PRESENT_PATH localPath = *pVidPnPresentPath;
        BOOLEAN supportModified = FALSE;

        if (!(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING &&
              pEnumCofuncModality->EnumPivot.VidPnSourceId == pVidPnPresentPath->VidPnSourceId &&
              pEnumCofuncModality->EnumPivot.VidPnTargetId == pVidPnPresentPath->VidPnTargetId)) {
            if (pVidPnPresentPath->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
                RtlZeroMemory(&localPath.ContentTransformation.ScalingSupport,
                              sizeof(D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT));
                localPath.ContentTransformation.ScalingSupport.Identity = 1u;
                localPath.ContentTransformation.ScalingSupport.Centered = 1u;
                supportModified = TRUE;
            }
        }

        if (!(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION &&
              pEnumCofuncModality->EnumPivot.VidPnSourceId == pVidPnPresentPath->VidPnSourceId &&
              pEnumCofuncModality->EnumPivot.VidPnTargetId == pVidPnPresentPath->VidPnTargetId)) {
            if (pVidPnPresentPath->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
                RtlZeroMemory(&localPath.ContentTransformation.RotationSupport,
                              sizeof(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT));
                /* Strictly WDDM 1.2 (WIN8, 0x300E): do NOT set Offset0..Offset270 which
                 * require interface version >= WDDM1_3_PATH_INDEPENDENT_ROTATION (0x4003). */
                localPath.ContentTransformation.RotationSupport.Identity = 1u;
                supportModified = TRUE;
            }
        }

        if (supportModified) {
            status = pVidPnTopologyInterface->pfnUpdatePathSupportInfo(
                hVidPnTopology, &localPath);
            if (!NT_SUCCESS(status)) {
                break;
            }
        }

        /* 5. Advance to next topology path and release previous path */
        pVidPnPresentPathTemp = pVidPnPresentPath;
        pVidPnPresentPath     = NULL;
        status = pVidPnTopologyInterface->pfnAcquireNextPathInfo(
            hVidPnTopology, pVidPnPresentPathTemp, &pVidPnPresentPath);
        if (!NT_SUCCESS(status)) {
            break;
        }

        {
            NTSTATUS relStatus = pVidPnTopologyInterface->pfnReleasePathInfo(
                hVidPnTopology, pVidPnPresentPathTemp);
            pVidPnPresentPathTemp = NULL;
            if (!NT_SUCCESS(relStatus)) {
                status = relStatus;
                break;
            }
        }
    }

    if (status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        status == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        status = STATUS_SUCCESS;
    }

    /* Cleanly release any DMM handles still held on early error exit */
    if (pVidPnSourceModeSetInterface != NULL &&
        hVidPnSourceModeSet != 0 &&
        pVidPnPinnedSourceModeInfo != NULL) {
        (void)pVidPnSourceModeSetInterface->pfnReleaseModeInfo(
            hVidPnSourceModeSet, pVidPnPinnedSourceModeInfo);
    }
    if (pVidPnTargetModeSetInterface != NULL &&
        hVidPnTargetModeSet != 0 &&
        pVidPnPinnedTargetModeInfo != NULL) {
        (void)pVidPnTargetModeSetInterface->pfnReleaseModeInfo(
            hVidPnTargetModeSet, pVidPnPinnedTargetModeInfo);
    }
    if (pVidPnTopologyInterface != NULL && hVidPnTopology != 0) {
        if (pVidPnPresentPath != NULL) {
            (void)pVidPnTopologyInterface->pfnReleasePathInfo(
                hVidPnTopology, pVidPnPresentPath);
        }
        if (pVidPnPresentPathTemp != NULL) {
            (void)pVidPnTopologyInterface->pfnReleasePathInfo(
                hVidPnTopology, pVidPnPresentPathTemp);
        }
    }
    if (pVidPnInterface != NULL) {
        if (hVidPnSourceModeSet != 0) {
            (void)pVidPnInterface->pfnReleaseSourceModeSet(
                pEnumCofuncModality->hConstrainingVidPn, hVidPnSourceModeSet);
        }
        if (hVidPnTargetModeSet != 0) {
            (void)pVidPnInterface->pfnReleaseTargetModeSet(
                pEnumCofuncModality->hConstrainingVidPn, hVidPnTargetModeSet);
        }
    }

    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_ENUM_COFUNC_MODALITY, status);
    }
    return status;
}

NTSTATUS APIENTRY AgxKmdodSetVidPnSourceVisibility(
    _In_ CONST HANDLE                            hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY *pSetVidPnSourceVisibility)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pSetVidPnSourceVisibility == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_SET_VISIBILITY);

    /* Explicitly handle D3DDDI_ID_ALL (0xFFFFFFFF) per WDDM KMDOD contract (bdd_dmm.cxx:474) */
    const D3DDDI_VIDEO_PRESENT_SOURCE_ID reqSrc = pSetVidPnSourceVisibility->VidPnSourceId;
    if (reqSrc != D3DDDI_ID_ALL && reqSrc >= AGX_KMDOD_MAX_VIEWS) {
        AgxDiagRecordFailure(adapter, AGX_DDI_SET_VISIBILITY, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    const ULONG startSrc = (reqSrc == D3DDDI_ID_ALL) ? 0u : reqSrc;
    const ULONG endSrc   = (reqSrc == D3DDDI_ID_ALL) ? AGX_KMDOD_MAX_VIEWS : (reqSrc + 1u);

    for (ULONG s = startSrc; s < endSrc; ++s) {
        adapter->TargetVisible[s] = pSetVidPnSourceVisibility->Visible;
        if (s == AGX_TARGET_INTERNAL_EDP) {
            adapter->SourceVisible = pSetVidPnSourceVisibility->Visible;
            if (adapter->WddmCtrl.initialized) {
                adapter->WddmCtrl.source_visible =
                    (pSetVidPnSourceVisibility->Visible != FALSE);
            }
            if (!pSetVidPnSourceVisibility->Visible &&
                adapter->PanelSurface.base != NULL &&
                adapter->PanelMappedBytes > 0u &&
                (adapter->PostDisplayAcquired || adapter->CommitCount > 0u)) {
                RtlZeroMemory(adapter->PanelSurface.base, adapter->PanelMappedBytes);
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodCommitVidPn(
    _In_ CONST HANDLE               hAdapter,
    _In_ CONST DXGKARG_COMMITVIDPN *pCommitVidPn)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pCommitVidPn == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started) {
        AgxDiagRecordFailure(adapter, AGX_DDI_COMMIT_VIDPN, STATUS_UNSUCCESSFUL);
        return STATUS_UNSUCCESSFUL;
    }

    /* Explicitly handle D3DDDI_ID_ALL (0xFFFFFFFF) per WDK DXGKARG_COMMITVIDPN contract!
     * Windows 11 DMM passes D3DDDI_ID_ALL on full-topology atomic commits. */
    const D3DDDI_VIDEO_PRESENT_SOURCE_ID reqSrc = pCommitVidPn->AffectedVidPnSourceId;
    if (reqSrc != D3DDDI_ID_ALL && reqSrc >= AGX_KMDOD_MAX_VIEWS) {
        AgxDiagRecordFailure(adapter, AGX_DDI_COMMIT_VIDPN,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (pCommitVidPn->Flags.PathPoweredOff) {
        AgxDiagTraceDdi(adapter, AGX_DDI_COMMIT_VIDPN);
        return STATUS_SUCCESS;
    }

    const ULONG startSrc = (reqSrc == D3DDDI_ID_ALL) ? 0u : reqSrc;
    const ULONG endSrc   = (reqSrc == D3DDDI_ID_ALL) ? AGX_KMDOD_MAX_VIEWS : (reqSrc + 1u);

    NTSTATUS                                 status = STATUS_SUCCESS;
    SIZE_T                                   numPaths = 0u;
    D3DKMDT_HVIDPNTOPOLOGY                   hVidPnTopology = 0;
    D3DKMDT_HVIDPNSOURCEMODESET              hVidPnSourceModeSet = 0;
    CONST DXGK_VIDPN_INTERFACE              *pVidPnInterface = NULL;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE      *pVidPnTopologyInterface = NULL;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *pVidPnSourceModeSetInterface = NULL;
    CONST D3DKMDT_VIDPN_PRESENT_PATH        *pVidPnPresentPath = NULL;
    CONST D3DKMDT_VIDPN_SOURCE_MODE         *pPinnedSourceMode = NULL;

    status = adapter->DxgkInterface.DxgkCbQueryVidPnInterface(
        pCommitVidPn->hFunctionalVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1,
        &pVidPnInterface);
    if (!NT_SUCCESS(status)) {
        goto CommitVidPnExit;
    }

    status = pVidPnInterface->pfnGetTopology(
        pCommitVidPn->hFunctionalVidPn,
        &hVidPnTopology,
        &pVidPnTopologyInterface);
    if (!NT_SUCCESS(status)) {
        goto CommitVidPnExit;
    }

    status = pVidPnTopologyInterface->pfnGetNumPaths(hVidPnTopology, &numPaths);
    if (!NT_SUCCESS(status)) {
        goto CommitVidPnExit;
    }

    if (numPaths == 0u) {
        adapter->VidPnActive = FALSE;
        status = STATUS_SUCCESS;
        goto CommitVidPnExit;
    }
    if (numPaths > AGX_KMDOD_MAX_CHILDREN) {
        status = STATUS_GRAPHICS_VIDPN_TOPOLOGY_NOT_SUPPORTED;
        goto CommitVidPnExit;
    }

    for (ULONG srcId = startSrc; srcId < endSrc; ++srcId) {
        status = pVidPnInterface->pfnAcquireSourceModeSet(
            pCommitVidPn->hFunctionalVidPn,
            srcId,
            &hVidPnSourceModeSet,
            &pVidPnSourceModeSetInterface);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        status = pVidPnSourceModeSetInterface->pfnAcquirePinnedModeInfo(
            hVidPnSourceModeSet, &pPinnedSourceMode);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        if (pPinnedSourceMode == NULL) {
            adapter->VidPnActive = FALSE;
            (void)pVidPnInterface->pfnReleaseSourceModeSet(
                pCommitVidPn->hFunctionalVidPn, hVidPnSourceModeSet);
            hVidPnSourceModeSet = 0;
            continue;
        }

        status = AgxIsVidPnSourceModeFieldsValid(adapter, pPinnedSourceMode);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        SIZE_T numPathsFromSource = 0u;
        status = pVidPnTopologyInterface->pfnGetNumPathsFromSource(
            hVidPnTopology, srcId, &numPathsFromSource);
        if (status == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY || numPathsFromSource == 0u) {
            adapter->VidPnActive = FALSE;
            (void)pVidPnSourceModeSetInterface->pfnReleaseModeInfo(
                hVidPnSourceModeSet, pPinnedSourceMode);
            pPinnedSourceMode = NULL;
            (void)pVidPnInterface->pfnReleaseSourceModeSet(
                pCommitVidPn->hFunctionalVidPn, hVidPnSourceModeSet);
            hVidPnSourceModeSet = 0;
            continue;
        }
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }
        if (numPathsFromSource != 1u) {
            status = STATUS_GRAPHICS_VIDPN_TOPOLOGY_NOT_SUPPORTED;
            goto CommitVidPnExit;
        }

        D3DDDI_VIDEO_PRESENT_TARGET_ID targetId = D3DDDI_ID_UNINITIALIZED;
        status = pVidPnTopologyInterface->pfnEnumPathTargetsFromSource(
            hVidPnTopology, srcId, 0u, &targetId);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }
        if (targetId != AGX_KMDOD_PANEL_CHILD_UID) {
            status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
            goto CommitVidPnExit;
        }

        status = pVidPnTopologyInterface->pfnAcquirePathInfo(
            hVidPnTopology, srcId, targetId, &pVidPnPresentPath);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        status = AgxIsVidPnPathFieldsValid(pVidPnPresentPath);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        /* Commit validated single-source (0 -> 0) active mode */
        adapter->ActiveSrcWidth  = pPinnedSourceMode->Format.Graphics.PrimSurfSize.cx;
        adapter->ActiveSrcHeight = pPinnedSourceMode->Format.Graphics.PrimSurfSize.cy;
        adapter->ActiveScaling   = pVidPnPresentPath->ContentTransformation.Scaling;
        adapter->ActiveRotation  = pVidPnPresentPath->ContentTransformation.Rotation;
        adapter->VidPnActive     = TRUE;

        if (adapter->PanelSurface.base != NULL &&
            adapter->PanelMappedBytes > 0u &&
            (adapter->ActiveSrcWidth < adapter->PanelSurface.width ||
             adapter->ActiveSrcHeight < adapter->PanelSurface.height)) {
            /* Clear framebuffer border area for centered scaled modes */
            RtlZeroMemory(adapter->PanelSurface.base, adapter->PanelMappedBytes);
        }

        (void)pVidPnTopologyInterface->pfnReleasePathInfo(
            hVidPnTopology, pVidPnPresentPath);
        pVidPnPresentPath = NULL;
        (void)pVidPnSourceModeSetInterface->pfnReleaseModeInfo(
            hVidPnSourceModeSet, pPinnedSourceMode);
        pPinnedSourceMode = NULL;
        (void)pVidPnInterface->pfnReleaseSourceModeSet(
            pCommitVidPn->hFunctionalVidPn, hVidPnSourceModeSet);
        hVidPnSourceModeSet = 0;
    }

    status = STATUS_SUCCESS;

CommitVidPnExit:
    if (pVidPnSourceModeSetInterface != NULL &&
        hVidPnSourceModeSet != 0 &&
        pPinnedSourceMode != NULL) {
        (void)pVidPnSourceModeSetInterface->pfnReleaseModeInfo(
            hVidPnSourceModeSet, pPinnedSourceMode);
    }
    if (pVidPnInterface != NULL &&
        pCommitVidPn->hFunctionalVidPn != 0 &&
        hVidPnSourceModeSet != 0) {
        (void)pVidPnInterface->pfnReleaseSourceModeSet(
            pCommitVidPn->hFunctionalVidPn, hVidPnSourceModeSet);
    }
    if (pVidPnTopologyInterface != NULL &&
        hVidPnTopology != 0 &&
        pVidPnPresentPath != NULL) {
        (void)pVidPnTopologyInterface->pfnReleasePathInfo(
            hVidPnTopology, pVidPnPresentPath);
    }

    if (NT_SUCCESS(status)) {
        adapter->CommitCount++;
        AgxDiagFlushCounters(adapter, AGX_DDI_COMMIT_VIDPN);
    } else {
        AgxDiagRecordFailure(adapter, AGX_DDI_COMMIT_VIDPN, status);
    }
    return status;
}

NTSTATUS APIENTRY AgxKmdodUpdateActiveVidPnPresentPath(
    _In_ CONST HANDLE                                hAdapter,
    _In_ CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *pUpdateActiveVidPnPresentPath)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pUpdateActiveVidPnPresentPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_UPDATE_ACTIVE_PATH);

    NTSTATUS status = AgxIsVidPnPathFieldsValid(
        &pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_UPDATE_ACTIVE_PATH, status);
        return status;
    }

    adapter->ActiveScaling =
        pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo.ContentTransformation.Scaling;
    adapter->ActiveRotation =
        pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo.ContentTransformation.Rotation;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodRecommendMonitorModes(
    _In_ CONST HANDLE                         hAdapter,
    _In_ CONST DXGKARG_RECOMMENDMONITORMODES *pRecommendMonitorModes)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pRecommendMonitorModes == NULL ||
        pRecommendMonitorModes->pMonitorSourceModeSetInterface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started) {
        AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES, STATUS_UNSUCCESSFUL);
        return STATUS_UNSUCCESSFUL;
    }
    if (pRecommendMonitorModes->VideoPresentTargetId != AGX_KMDOD_PANEL_CHILD_UID) {
        AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_RECOMMEND_MON_MODES);

    const UINT nativeW = (adapter->PanelSurface.width > 0u)
                             ? adapter->PanelSurface.width
                             : AGX_PANEL_DEFAULT_WIDTH;
    const UINT nativeH = (adapter->PanelSurface.height > 0u)
                             ? adapter->PanelSurface.height
                             : AGX_PANEL_DEFAULT_HEIGHT;

    /* 1. Preferred native Retina panel mode (2560x1664 or 2880x1864) */
    NTSTATUS status = AgxAddOneMonitorMode(
        pRecommendMonitorModes, nativeW, nativeH, TRUE);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES, status);
        return status;
    }

    /* 2. Clean 16:10 scaled modes (1920x1200, 1680x1050, 1440x900, 1280x800) */
    const UINT modeCount = (UINT)(sizeof(k_agx_scaled_modes_16_10) /
                                  sizeof(k_agx_scaled_modes_16_10[0]));
    for (UINT i = 0u; i < modeCount; ++i) {
        const UINT w = k_agx_scaled_modes_16_10[i].Width;
        const UINT h = k_agx_scaled_modes_16_10[i].Height;
        if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
            status = AgxAddOneMonitorMode(
                pRecommendMonitorModes, w, h, FALSE);
            if (!NT_SUCCESS(status)) {
                AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES, status);
                return status;
            }
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodQueryVidPnHWCapability(
    _In_    CONST HANDLE                    hAdapter,
    _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (pVidPnHWCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pVidPnHWCaps->SourceId >= AGX_KMDOD_MAX_VIEWS) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_VIDPN_HW_CAPS,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (pVidPnHWCaps->TargetId != AGX_KMDOD_PANEL_CHILD_UID) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_VIDPN_HW_CAPS,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_VIDPN_HW_CAPS);
    RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps, sizeof(pVidPnHWCaps->VidPnHWCaps));
    pVidPnHWCaps->VidPnHWCaps.DriverRotation     = 0u;
    pVidPnHWCaps->VidPnHWCaps.DriverScaling      = 0u;
    pVidPnHWCaps->VidPnHWCaps.DriverCloning      = 0u;
    pVidPnHWCaps->VidPnHWCaps.DriverColorConvert = 1u;
    return STATUS_SUCCESS;
}

static dcp_rect_t AgxWinRectToDcp(_In_ const RECT *WinRect)
{
    dcp_rect_t dr;
    dr.left   = (WinRect->left > 0) ? (uint32_t)WinRect->left : 0u;
    dr.top    = (WinRect->top > 0) ? (uint32_t)WinRect->top : 0u;
    dr.right  = (WinRect->right > 0) ? (uint32_t)WinRect->right : 0u;
    dr.bottom = (WinRect->bottom > 0) ? (uint32_t)WinRect->bottom : 0u;
    return dr;
}

static BOOLEAN AgxWinRectCoveredByMoves(
    _In_ const RECT                               *Rect,
    _In_reads_(NumMoves) const D3DKMT_MOVE_RECT   *Moves,
    _In_ ULONG                                     NumMoves)
{
    for (ULONG i = 0u; i < NumMoves; ++i) {
        const RECT *m = &Moves[i].DestRect;
        if (m->left <= Rect->left && m->top <= Rect->top &&
            m->right >= Rect->right && m->bottom >= Rect->bottom) {
            return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS AgxBlitWinRect(
    _In_    const dcp_surface_desc_t *Src,
    _In_    const dcp_surface_desc_t *Dst,
    _In_    const RECT               *WinRect,
    _Inout_ dcp_blit_stats_t         *Stats)
{
    if (WinRect->right <= WinRect->left || WinRect->bottom <= WinRect->top) {
        return STATUS_SUCCESS;
    }
    dcp_rect_t dr = AgxWinRectToDcp(WinRect);
    if (!dcp_blit_bgra8_to_10bit_rect(Src, Dst, &dr, Stats)) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodPresentDisplayOnly(
    _In_ CONST HANDLE                       hAdapter,
    _In_ CONST DXGKARG_PRESENT_DISPLAYONLY *pPresentDisplayOnly)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pPresentDisplayOnly == NULL ||
        pPresentDisplayOnly->VidPnSourceId >= AGX_KMDOD_MAX_VIEWS) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started || adapter->PowerState != PowerDeviceD0) {
        return STATUS_SUCCESS;
    }

#if (AGX_KMDOD_MAX_VIEWS > 1)
    /* Target 1 (External USB-C DisplayPort Alt-Mode): keep Target 0 completely untouched */
    if (pPresentDisplayOnly->VidPnSourceId == AGX_TARGET_EXTERNAL_DP) {
        if (!adapter->TargetVisible[AGX_TARGET_EXTERNAL_DP] ||
            !adapter->WddmCtrl.initialized ||
            !adapter->WddmCtrl.targets[AGX_TARGET_EXTERNAL_DP].connected ||
            adapter->ExtDisplaySurface.base == NULL ||
            adapter->ExtDisplaySurface.width == 0u ||
            adapter->ExtDisplaySurface.height == 0u) {
            return STATUS_SUCCESS;
        }
        if (pPresentDisplayOnly->pSource == NULL ||
            pPresentDisplayOnly->BytesPerPixel != 4u ||
            pPresentDisplayOnly->Pitch <= 0 ||
            ((ULONG)pPresentDisplayOnly->Pitch & 3u) != 0u ||
            (ULONGLONG)(ULONG)pPresentDisplayOnly->Pitch <
                (ULONGLONG)adapter->ExtDisplaySurface.width * 4ULL) {
            return STATUS_INVALID_PARAMETER;
        }
        dcp_surface_desc_t extSrc;
        extSrc.base         = pPresentDisplayOnly->pSource;
        extSrc.width        = adapter->ExtDisplaySurface.width;
        extSrc.height       = adapter->ExtDisplaySurface.height;
        extSrc.stride_bytes = (uint32_t)pPresentDisplayOnly->Pitch;
        extSrc.format       = DCP_FMT_B8G8R8X8;
        dcp_rect_t fullRect;
        fullRect.left   = 0u;
        fullRect.top    = 0u;
        fullRect.right  = adapter->ExtDisplaySurface.width;
        fullRect.bottom = adapter->ExtDisplaySurface.height;
        return dcp_blit_bgra8_to_10bit_rect(
                   &extSrc, &adapter->ExtDisplaySurface, &fullRect, &adapter->BlitStats)
                   ? STATUS_SUCCESS
                   : STATUS_INVALID_PARAMETER;
    }
#endif

    if (!adapter->SourceVisible || adapter->PanelSurface.base == NULL ||
        adapter->PanelSurface.width == 0u || adapter->PanelSurface.height == 0u) {
        const ULONG cnt = ++adapter->PresentCount;
        if ((cnt & (cnt - 1u)) == 0u) {
            AgxDiagFlushCounters(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY);
        }
        return STATUS_SUCCESS;
    }

    const uint32_t activeW =
        (adapter->VidPnActive && adapter->ActiveSrcWidth > 0u &&
         adapter->ActiveSrcWidth <= adapter->PanelSurface.width)
            ? adapter->ActiveSrcWidth
            : adapter->PanelSurface.width;
    const uint32_t activeH =
        (adapter->VidPnActive && adapter->ActiveSrcHeight > 0u &&
         adapter->ActiveSrcHeight <= adapter->PanelSurface.height)
            ? adapter->ActiveSrcHeight
            : adapter->PanelSurface.height;
    const BOOLEAN isNativeSize =
        (activeW == adapter->PanelSurface.width && activeH == adapter->PanelSurface.height)
            ? TRUE
            : FALSE;

    if (pPresentDisplayOnly->pSource == NULL ||
        pPresentDisplayOnly->BytesPerPixel != 4u ||
        pPresentDisplayOnly->Pitch <= 0 ||
        ((ULONG)pPresentDisplayOnly->Pitch & 3u) != 0u ||
        (ULONGLONG)(ULONG)pPresentDisplayOnly->Pitch <
            (ULONGLONG)activeW * 4ULL) {
        AgxDiagRecordFailure(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    /* Notify power governor of active presentation frame */
    if (adapter->PowerGov.initialized) {
        (void)agx_power_gov_on_workload(&adapter->PowerGov, 1u, false,
                                        AgxQueryNowMs(adapter), NULL);
    }

    const BOOLEAN hasDirty = (pPresentDisplayOnly->NumDirtyRects > 0u &&
                              pPresentDisplayOnly->pDirtyRect != NULL) ? TRUE : FALSE;
    const BOOLEAN hasMoves = (pPresentDisplayOnly->NumMoves > 0u &&
                              pPresentDisplayOnly->pMoves != NULL) ? TRUE : FALSE;

    /* Zero-copy DirectFlip fast-path only when a real hardware DCP flip callback is wired */
    if (isNativeSize && !hasDirty && !hasMoves && adapter->EnableDirectFlip &&
        adapter->PanelFormat == DCP_FMT_B8G8R8X8 &&
        adapter->DirectFlip.initialized &&
        adapter->DirectFlip.dcp_ops.commit_flip != NULL) {
        const PHYSICAL_ADDRESS srcPa = MmGetPhysicalAddress(pPresentDisplayOnly->pSource);
        if (srcPa.QuadPart != 0 &&
            ((ULONGLONG)srcPa.QuadPart & (AGX_DF_DEFAULT_PA_ALIGN - 1ULL)) == 0ULL) {
            agx_df_surface_desc_t dfSurf;
            RtlZeroMemory(&dfSurf, sizeof(dfSurf));
            dfSurf.phys_addr    = (uint64_t)srcPa.QuadPart;
            dfSurf.cpu_ptr      = pPresentDisplayOnly->pSource;
            dfSurf.width        = adapter->PanelSurface.width;
            dfSurf.height       = adapter->PanelSurface.height;
            dfSurf.stride_bytes = (uint32_t)pPresentDisplayOnly->Pitch;
            dfSurf.size_bytes   = (uint64_t)dfSurf.stride_bytes * (uint64_t)dfSurf.height;
            dfSurf.format       = DCP_FMT_B8G8R8X8;

            agx_df_fallback_reason_t fbReason = AGX_DF_FALLBACK_NONE;
            if (agx_df_can_directflip(&adapter->DirectFlip, &dfSurf, &fbReason)) {
                uint32_t swapId = 0u;
                if (adapter->DirectFlip.dcp_ops.commit_flip(
                        adapter->DirectFlip.dcp_ops.ctx,
                        dfSurf.phys_addr,
                        0ULL,
                        dfSurf.width,
                        dfSurf.height,
                        dfSurf.stride_bytes,
                        dfSurf.format,
                        false,
                        adapter->DirectFlip.current_frame_period_ns,
                        &swapId)) {
                    adapter->DirectFlipZeroCopyHits++;
                    const ULONG cnt = ++adapter->PresentCount;
                    if ((cnt & (cnt - 1u)) == 0u) {
                        AgxDiagFlushCounters(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY);
                    }
                    return STATUS_SUCCESS;
                }
            }
        }
    }

    /* Windows desktop surface is B8G8R8X8; center inside PanelSurface for scaled 16:10 modes */
    dcp_surface_desc_t src;
    src.base         = pPresentDisplayOnly->pSource;
    src.width        = activeW;
    src.height       = activeH;
    src.stride_bytes = (uint32_t)pPresentDisplayOnly->Pitch;
    src.format       = DCP_FMT_B8G8R8X8;

    dcp_surface_desc_t dst = adapter->PanelSurface;
    if (!isNativeSize) {
        const uint32_t offX = (adapter->PanelSurface.width - activeW) / 2u;
        const uint32_t offY = (adapter->PanelSurface.height - activeH) / 2u;
        dst.base = (PUCHAR)adapter->PanelSurface.base +
                   (SIZE_T)offY * (SIZE_T)adapter->PanelSurface.stride_bytes +
                   (SIZE_T)offX * 4u;
        dst.width  = activeW;
        dst.height = activeH;
    }

    const ULONG numMoves = hasMoves ? pPresentDisplayOnly->NumMoves : 0u;
    const ULONG numDirty = hasDirty ? pPresentDisplayOnly->NumDirtyRects : 0u;

    /* Fast stack-allocated batch path: moves FIRST, then deduplicated dirty rects */
    if (numMoves <= AGX_KMDOD_STACK_MOVES && numDirty <= AGX_KMDOD_STACK_DIRTY) {
        dcp_move_rect_t moves[AGX_KMDOD_STACK_MOVES];
        dcp_rect_t      dirty[AGX_KMDOD_STACK_DIRTY];

        for (ULONG i = 0u; i < numMoves; ++i) {
            const D3DKMT_MOVE_RECT *wm = &pPresentDisplayOnly->pMoves[i];
            moves[i].src_x = (wm->SourcePoint.x > 0) ? (uint32_t)wm->SourcePoint.x : 0u;
            moves[i].src_y = (wm->SourcePoint.y > 0) ? (uint32_t)wm->SourcePoint.y : 0u;
            moves[i].dst   = AgxWinRectToDcp(&wm->DestRect);
        }
        for (ULONG i = 0u; i < numDirty; ++i) {
            dirty[i] = AgxWinRectToDcp(&pPresentDisplayOnly->pDirtyRect[i]);
        }

        if (!dcp_blit_present_moves_and_dirty(
                &src,
                &dst,
                (numMoves > 0u) ? moves : NULL,
                numMoves,
                (numDirty > 0u) ? dirty : NULL,
                numDirty,
                &adapter->BlitStats)) {
            AgxDiagRecordFailure(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY, STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
        {
            const ULONG cnt = ++adapter->PresentCount;
            if ((cnt & (cnt - 1u)) == 0u) {
                AgxDiagFlushCounters(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY);
            }
        }
        return STATUS_SUCCESS;
    }

    /* Overflow path for frames with >32 moves or >64 dirty rects (zero heap alloc) */
    for (ULONG i = 0u; i < numMoves; ++i) {
        NTSTATUS st = AgxBlitWinRect(
            &src, &dst,
            &pPresentDisplayOnly->pMoves[i].DestRect,
            &adapter->BlitStats);
        if (!NT_SUCCESS(st)) {
            AgxDiagRecordFailure(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY, st);
            return st;
        }
        adapter->BlitStats.moves_processed++;
    }

    for (ULONG i = 0u; i < numDirty; ++i) {
        if (numMoves > 0u &&
            AgxWinRectCoveredByMoves(&pPresentDisplayOnly->pDirtyRect[i],
                                     pPresentDisplayOnly->pMoves, numMoves)) {
            adapter->BlitStats.rects_deduplicated++;
            continue;
        }
        NTSTATUS st = AgxBlitWinRect(
            &src, &dst,
            &pPresentDisplayOnly->pDirtyRect[i],
            &adapter->BlitStats);
        if (!NT_SUCCESS(st)) {
            AgxDiagRecordFailure(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY, st);
            return st;
        }
    }
    {
        const ULONG cnt = ++adapter->PresentCount;
        if ((cnt & (cnt - 1u)) == 0u) {
            AgxDiagFlushCounters(adapter, AGX_DDI_PRESENT_DISPLAY_ONLY);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodStopDeviceAndReleasePostDisplayOwnership(
    _In_  PVOID                          MiniportDeviceContext,
    _In_  D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION      DisplayInfo)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(TargetId);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || DisplayInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AgxDiagFlushCounters(adapter, AGX_DDI_STOP_RELEASE_POST);

    /* Only blank and hand back the POST framebuffer if we actually acquired POST
     * ownership; never blank BasicDisplay's live GOP screen on Non-POST teardown. */
    if (adapter->PostDisplayAcquired && adapter->PostDisplayInfo.PhysicAddress.QuadPart > 0) {
        if (adapter->PanelSurface.base != NULL && adapter->PanelMappedBytes > 0u) {
            RtlZeroMemory(adapter->PanelSurface.base, adapter->PanelMappedBytes);
        }
        *DisplayInfo = adapter->PostDisplayInfo;
        DisplayInfo->TargetId = AGX_KMDOD_PANEL_CHILD_UID;
        if (DisplayInfo->ColorFormat != D3DDDIFMT_A8R8G8B8 &&
            DisplayInfo->ColorFormat != D3DDDIFMT_X8R8G8B8) {
            DisplayInfo->ColorFormat = D3DDDIFMT_X8R8G8B8;
        }
    } else {
        RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
        DisplayInfo->TargetId = D3DDDI_ID_UNINITIALIZED;
    }
    adapter->PostDisplayAcquired = FALSE;
    return AgxKmdodStopDevice(MiniportDeviceContext);
}

NTSTATUS APIENTRY AgxKmdodSystemDisplayEnable(
    _In_  PVOID                                MiniportDeviceContext,
    _In_  D3DDDI_VIDEO_PRESENT_TARGET_ID       TargetId,
    _In_  PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
    _Out_ UINT                                *Width,
    _Out_ UINT                                *Height,
    _Out_ D3DDDIFORMAT                        *ColorFormat)
{
    UNREFERENCED_PARAMETER(TargetId);
    UNREFERENCED_PARAMETER(Flags);

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || adapter->PanelSurface.base == NULL ||
        Width == NULL || Height == NULL || ColorFormat == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    adapter->SystemDisplayActive = TRUE;
    *Width       = adapter->PanelSurface.width;
    *Height      = adapter->PanelSurface.height;
    *ColorFormat = D3DDDIFMT_A8R8G8B8;
    return STATUS_SUCCESS;
}

VOID APIENTRY AgxKmdodSystemDisplayWrite(
    _In_ PVOID MiniportDeviceContext,
    _In_ PVOID Source,
    _In_ UINT  SourceWidth,
    _In_ UINT  SourceHeight,
    _In_ UINT  SourceStride,
    _In_ UINT  PositionX,
    _In_ UINT  PositionY)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || !adapter->SystemDisplayActive ||
        adapter->PanelSurface.base == NULL || Source == NULL ||
        SourceWidth == 0u || SourceHeight == 0u) {
        return;
    }
    if (PositionX >= adapter->PanelSurface.width ||
        PositionY >= adapter->PanelSurface.height) {
        return;
    }

    const uint32_t max_w  = adapter->PanelSurface.width - PositionX;
    const uint32_t max_h  = adapter->PanelSurface.height - PositionY;
    const uint32_t blit_w = (SourceWidth < max_w) ? SourceWidth : max_w;
    const uint32_t blit_h = (SourceHeight < max_h) ? SourceHeight : max_h;

    /* HIGH_LEVEL / BugCheck safety: verify stride & 4-byte alignment without locks or allocs */
    if ((uint64_t)SourceStride < (uint64_t)blit_w * 4ULL ||
        (SourceStride & 3u) != 0u ||
        ((uintptr_t)Source & 3u) != 0u ||
        ((uintptr_t)adapter->PanelSurface.base & 3u) != 0u ||
        (adapter->PanelSurface.stride_bytes & 3u) != 0u) {
        return;
    }

    const uint8_t *src_row = (const uint8_t *)Source;
    uint8_t *dst_row = (uint8_t *)adapter->PanelSurface.base +
                       (size_t)PositionY * (size_t)adapter->PanelSurface.stride_bytes +
                       (size_t)PositionX * 4u;

    for (uint32_t y = 0u; y < blit_h; ++y) {
        if (adapter->PanelSurface.format == DCP_FMT_B8G8R8X8) {
            dcp_copy_row_bgra8(
                (const uint32_t *)(const void *)src_row,
                (uint32_t *)(void *)dst_row,
                blit_w);
        } else if (adapter->PanelSurface.format == DCP_FMT_X2R10G10B10) {
            dcp_convert_row_bgra8_to_x2r10g10b10(
                (const uint32_t *)(const void *)src_row,
                (uint32_t *)(void *)dst_row,
                blit_w);
        } else {
            dcp_convert_row_bgra8_to_x2b10g10r10(
                (const uint32_t *)(const void *)src_row,
                (uint32_t *)(void *)dst_row,
                blit_w);
        }
        src_row += SourceStride;
        dst_row += adapter->PanelSurface.stride_bytes;
    }
}

/* ==========================================================================
 * WDDM 3.x VSync, ScanLine, Multi-Engine Node & TDR DDI Handlers
 * ========================================================================== */

NTSTATUS APIENTRY AgxDdiControlInterrupt(
    _In_ CONST HANDLE              hAdapter,
    _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
    _In_ BOOLEAN                   EnableInterrupt)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    if (InterruptType == DXGK_INTERRUPT_DISPLAYONLY_VSYNC ||
        InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
        (void)agx_wddm_control_interrupt(&adapter->WddmCtrl,
                                         EnableInterrupt != FALSE,
                                         AgxQueryNowNs(adapter));
        if (!adapter->HasHardwareVsyncIrq && adapter->EnableVsyncPacing) {
            if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
                AgxKmdodSyncVsyncTimer(adapter);
            } else {
                InterlockedExchange(&adapter->VsyncTimerSyncPending, 1);
                if (adapter->DxgkInterface.DxgkCbQueueDpc != NULL) {
                    adapter->DxgkInterface.DxgkCbQueueDpc(
                        adapter->DxgkInterface.DeviceHandle);
                }
            }
        }
        return STATUS_SUCCESS;
    }
    /* Per WDK DXGKDDI_CONTROLINTERRUPT spec: return STATUS_NOT_IMPLEMENTED for
     * unsupported interrupt types. */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS APIENTRY AgxDdiGetScanLine(
    _In_    CONST HANDLE         hAdapter,
    _Inout_ DXGKARG_GETSCANLINE *pGetScanLine)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || pGetScanLine == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }

    const D3DDDI_VIDEO_PRESENT_TARGET_ID tid = pGetScanLine->VidPnTargetId;
    if (tid != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_INVALID_PARAMETER;
    }

    bool inVblank = true;
    uint32_t scanLine = 0u;
    if (!agx_wddm_get_scanline(&adapter->WddmCtrl, AgxQueryNowNs(adapter),
                               &inVblank, &scanLine)) {
        return STATUS_UNSUCCESSFUL;
    }
    pGetScanLine->InVerticalBlank = inVblank ? TRUE : FALSE;
    pGetScanLine->ScanLine        = scanLine;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiResetFromTimeout(_In_ CONST HANDLE hAdapter)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    const BOOLEAN lockHeld = (KeGetCurrentIrql() <= APC_LEVEL) ? TRUE : FALSE;
    if (lockHeld) {
        ExAcquireFastMutex(&adapter->DrmBridgeLock);
    }
    agx_fw_status_t st = agx_wddm_reset_from_timeout(
        &adapter->WddmCtrl, AgxQueryNowMs(adapter), true, NULL, 0u, NULL);
    if (adapter->DrmBridge.initialized && adapter->FwQueueMgr.inflight_count == 0u) {
        adapter->DrmBridge.reserved_tvb_outstanding = 0u;
    }
    if (lockHeld) {
        ExReleaseFastMutex(&adapter->DrmBridgeLock);
    }
    return (st == AGX_FW_OK) ? STATUS_SUCCESS : STATUS_DEVICE_REMOVED;
}

NTSTATUS APIENTRY AgxDdiRestartFromTimeout(_In_ CONST HANDLE hAdapter)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)hAdapter;
    if (adapter == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    const BOOLEAN lockHeld = (KeGetCurrentIrql() <= APC_LEVEL) ? TRUE : FALSE;
    if (lockHeld) {
        ExAcquireFastMutex(&adapter->DrmBridgeLock);
    }
    bool ok = agx_wddm_restart_from_timeout(
        &adapter->WddmCtrl, AgxQueryNowMs(adapter), AgxQueryNowNs(adapter));
    if (lockHeld) {
        ExReleaseFastMutex(&adapter->DrmBridgeLock);
    }
    return ok ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

NTSTATUS APIENTRY AgxDdiGetNodeMetadata(
    _In_  CONST HANDLE       hAdapter,
    _In_  UINT               NodeOrdinal,
    _Out_ DXGK_NODEMETADATA *pNodeMetadata)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(hAdapter);

    if (pNodeMetadata == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    agx_wddm_node_meta_t meta;
    if (!agx_wddm_get_node_metadata(NodeOrdinal, &meta)) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(pNodeMetadata, sizeof(*pNodeMetadata));
    switch (meta.engine_type) {
        case AGX_WDDM_ENGINE_3D:
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
            RtlCopyMemory(pNodeMetadata->FriendlyName, L"AGX 3D Graphics",
                          sizeof(L"AGX 3D Graphics"));
            break;
        case AGX_WDDM_ENGINE_COMPUTE:
            /* WDDM DXGK_ENGINE_TYPE has no separate COMPUTE enum; compute-only
             * CDM nodes report DXGK_ENGINE_TYPE_OTHER with FriendlyName. */
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_OTHER;
            RtlCopyMemory(pNodeMetadata->FriendlyName, L"AGX Compute CDM",
                          sizeof(L"AGX Compute CDM"));
            break;
        case AGX_WDDM_ENGINE_COPY:
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_COPY;
            RtlCopyMemory(pNodeMetadata->FriendlyName, L"AGX Copy DMA",
                          sizeof(L"AGX Copy DMA"));
            break;
        default:
            pNodeMetadata->EngineType = DXGK_ENGINE_TYPE_OTHER;
            break;
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Display Brightness DDI (DXGK_BRIGHTNESS_INTERFACE v1 / v2 / v3)
 * ========================================================================== */

NTSTATUS APIENTRY AgxDdiGetPossibleBrightness(
    _In_  PVOID  Context,
    _In_  ULONG  BufferSize,
    _Out_ PUCHAR LevelCount,
    _Out_writes_bytes_(BufferSize) PUCHAR BrightnessLevels)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (LevelCount != NULL) {
        *LevelCount = 0u;
    }
    if (adapter == NULL || LevelCount == NULL || BrightnessLevels == NULL ||
        !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    if (BufferSize < AGX_BRIGHTNESS_LEVEL_COUNT) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    uint8_t count = 0u;
    if (!agx_wddm_get_possible_brightness(&adapter->WddmCtrl,
                                          (uint8_t *)BrightnessLevels,
                                          BufferSize,
                                          &count)) {
        return STATUS_UNSUCCESSFUL;
    }
    *LevelCount = (UCHAR)count;
    return STATUS_SUCCESS;
}

static bool AgxEl2SetBacklightPwm(void *ctx, uint8_t level_pct, uint16_t pwm_duty)
{
    UNREFERENCED_PARAMETER(pwm_duty);
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)ctx;
    if (adapter != NULL && adapter->BlMmioValid && adapter->BlMmioVa != NULL) {
        WRITE_REGISTER_ULONG(
            (PULONG)((PUCHAR)adapter->BlMmioVa + AGX_EL2_BL_OFF_DISPLAY),
            (ULONG)level_pct);
    }
    return true;
}

NTSTATUS APIENTRY AgxDdiSetBrightness(
    _In_ PVOID Context,
    _In_ UCHAR Brightness)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    agx_dcp_backlight_ops_t blOps;
    blOps.ctx               = adapter;
    blOps.set_backlight_pwm = AgxEl2SetBacklightPwm;
    if (!agx_wddm_set_brightness(&adapter->WddmCtrl, (uint8_t)Brightness, &blOps)) {
        return STATUS_UNSUCCESSFUL;
    }
    adapter->CurrentBrightnessMillinits =
        agx_wddm_brightness_pct_to_millinits(adapter->WddmCtrl.brightness.current_level);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiGetBrightness(
    _In_  PVOID  Context,
    _Out_ PUCHAR Brightness)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || Brightness == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    uint8_t level = 0u;
    if (!agx_wddm_get_brightness(&adapter->WddmCtrl, &level)) {
        return STATUS_UNSUCCESSFUL;
    }
    *Brightness = (UCHAR)level;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiGetBrightnessCaps(
    _In_  PVOID                 Context,
    _Out_ DXGK_BRIGHTNESS_CAPS *BrightnessCaps)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || BrightnessCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(BrightnessCaps, sizeof(*BrightnessCaps));
    BrightnessCaps->SmoothBrightness   = 1u;
    BrightnessCaps->AdaptiveBrightness = 1u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiSetBrightnessState(
    _In_ PVOID                  Context,
    _In_ DXGK_BRIGHTNESS_STATE *BrightnessState)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || BrightnessState == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter->SmoothBrightnessEnabled =
        (BrightnessState->SmoothBrightness != 0u) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiSetBacklightOptimization(
    _In_ PVOID                             Context,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL OptimizationLevel)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    adapter->BacklightOptLevel = OptimizationLevel;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiGetBacklightReduction(
    _In_  PVOID                Context,
    _Out_ DXGK_BACKLIGHT_INFO *BacklightInfo)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || BacklightInfo == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(BacklightInfo, sizeof(*BacklightInfo));
    const USHORT level16 = (USHORT)(
        ((ULONG)adapter->WddmCtrl.brightness.current_level * 65535u + 50u) / 100u);
    BacklightInfo->BacklightUsersetting = level16;
    BacklightInfo->BacklightEffective   = level16;
    for (ULONG i = 0u; i < 256u; ++i) {
        const USHORT g = (USHORT)((i << 8) | i);
        BacklightInfo->GammaRamp.Red[i]   = g;
        BacklightInfo->GammaRamp.Green[i] = g;
        BacklightInfo->GammaRamp.Blue[i]  = g;
    }
    return STATUS_SUCCESS;
}

#ifdef DXGK_BRIGHTNESS_INTERFACE_VERSION_3
NTSTATUS APIENTRY AgxDdiSetBrightness3(
    _In_ PVOID                   Context,
    _In_ ULONG                   ChildUid,
    _In_ PDXGK_BRIGHTNESS_SET_IN pIn)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || pIn == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ChildUid != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_NOT_SUPPORTED;
    }

    UINT32 clampedMn = pIn->BrightnessMillinits;
    if (clampedMn < AGX_BRIGHTNESS_MIN_MILLINITS) {
        clampedMn = AGX_BRIGHTNESS_MIN_MILLINITS;
    } else if (clampedMn > AGX_BRIGHTNESS_MAX_MILLINITS) {
        clampedMn = AGX_BRIGHTNESS_MAX_MILLINITS;
    }

    const uint8_t pct = agx_wddm_millinits_to_brightness_pct(clampedMn);
    agx_dcp_backlight_ops_t blOps;
    blOps.ctx               = adapter;
    blOps.set_backlight_pwm = AgxEl2SetBacklightPwm;
    if (!agx_wddm_set_brightness(&adapter->WddmCtrl, pct, &blOps)) {
        return STATUS_UNSUCCESSFUL;
    }
    adapter->CurrentBrightnessMillinits = clampedMn;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiGetBrightness3(
    _In_  PVOID                    Context,
    _In_  ULONG                    ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_OUT pOut)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || pOut == NULL || !adapter->WddmCtrl.initialized) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ChildUid != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_NOT_SUPPORTED;
    }
    pOut->CurrentBrightnessMillinits = adapter->CurrentBrightnessMillinits;
    pOut->TargetBrightnessMillinits  = adapter->CurrentBrightnessMillinits;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiGetBrightnessCaps3(
    _In_  PVOID                 Context,
    _In_  ULONG                 ChildUid,
    _Out_ DXGK_BRIGHTNESS_CAPS *pBrightnessCaps)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || pBrightnessCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ChildUid != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_NOT_SUPPORTED;
    }
    RtlZeroMemory(pBrightnessCaps, sizeof(*pBrightnessCaps));
    pBrightnessCaps->SmoothBrightness   = 1u;
    pBrightnessCaps->AdaptiveBrightness = 1u;
    pBrightnessCaps->NitsBrightness     = 1u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiGetNitRanges(
    _In_  PVOID                             Context,
    _In_  ULONG                             ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT pOut)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL || pOut == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ChildUid != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_NOT_SUPPORTED;
    }
    RtlZeroMemory(pOut, sizeof(*pOut));
    pOut->NormalRangeCount                       = 1u;
    pOut->RangeCount                             = 1u;
    pOut->PreferredMaximumBrightness             = AGX_BRIGHTNESS_OPT_MILLINITS;
    pOut->SupportedRanges[0].MinimumLevelMillinit = AGX_BRIGHTNESS_MIN_MILLINITS;
    pOut->SupportedRanges[0].MaximumLevelMillinit = AGX_BRIGHTNESS_MAX_MILLINITS;
    pOut->SupportedRanges[0].StepSizeMillinit     = AGX_BRIGHTNESS_STEP_MILLINITS;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxDdiSetBacklightOptimization3(
    _In_ PVOID                             Context,
    _In_ ULONG                             ChildUid,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL OptimizationLevel)
{
    PAGED_CODE();

    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)Context;
    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ChildUid != AGX_KMDOD_PANEL_CHILD_UID) {
        return STATUS_NOT_SUPPORTED;
    }
    adapter->BacklightOptLevel = OptimizationLevel;
    return STATUS_SUCCESS;
}
#endif /* DXGK_BRIGHTNESS_INTERFACE_VERSION_3 */

#endif /* _KERNEL_MODE */

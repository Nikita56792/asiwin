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

static BOOLEAN AgxIsChildConnected(
    _In_opt_ const AGX_KMDOD_ADAPTER *Adapter,
    _In_     ULONG                    ChildUid)
{
    if (Adapter == NULL || !Adapter->Started || ChildUid >= AGX_KMDOD_MAX_CHILDREN) {
        return FALSE;
    }
    if (ChildUid == AGX_KMDOD_PANEL_CHILD_UID) {
        return TRUE;
    }
    return (Adapter->Children[ChildUid].Connected &&
            Adapter->WddmCtrl.initialized &&
            Adapter->WddmCtrl.targets[ChildUid].connected)
               ? TRUE
               : FALSE;
}

static VOID AgxUnmapChildFramebuffer(
    _Inout_ PAGX_KMDOD_ADAPTER Adapter,
    _In_    ULONG              ChildUid)
{
    if (Adapter == NULL || ChildUid >= AGX_KMDOD_MAX_CHILDREN) {
        return;
    }
    PAGX_KMDOD_CHILD_STATE child = &Adapter->Children[ChildUid];
    if (child->FbVirtBase != NULL) {
        const PVOID va = child->FbVirtBase;
        const SIZE_T bytes = child->FbMappedBytes;
        child->FbVirtBase     = NULL;
        child->FbMappedBytes  = 0u;
        child->Surface.base   = NULL;
        if (ChildUid == AGX_KMDOD_PANEL_CHILD_UID && Adapter->PanelVirtBase == va) {
            Adapter->PanelVirtBase     = NULL;
            Adapter->PanelMappedBytes  = 0u;
            Adapter->PanelSurface.base = NULL;
        } else if (ChildUid == AGX_KMDOD_EXTDP0_CHILD_UID && Adapter->ExtDisplayVirtBase == va) {
            Adapter->ExtDisplayVirtBase     = NULL;
            Adapter->ExtDisplayMappedBytes  = 0u;
            Adapter->ExtDisplaySurface.base = NULL;
        }
        MmUnmapIoSpace(va, bytes);
    }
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

    Adapter->Children[AGX_KMDOD_PANEL_CHILD_UID].FbPhysBase    = info->PhysicAddress;
    Adapter->Children[AGX_KMDOD_PANEL_CHILD_UID].FbMappedBytes = fb_bytes;
    Adapter->Children[AGX_KMDOD_PANEL_CHILD_UID].FbVirtBase    = mapped;
    Adapter->Children[AGX_KMDOD_PANEL_CHILD_UID].Surface       = Adapter->PanelSurface;
    return STATUS_SUCCESS;
}

static VOID AgxUnmapPanelFramebuffer(_Inout_ PAGX_KMDOD_ADAPTER Adapter)
{
    for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
        AgxUnmapChildFramebuffer(Adapter, cid);
    }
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
        BOOLEAN anyNotified = FALSE;
        for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
            if (!AgxIsChildConnected(adapter, cid) || !adapter->Children[cid].VidPnActive) {
                continue;
            }
            AGX_VSYNC_SYNC_CTX syncCtx;
            RtlZeroMemory(&syncCtx, sizeof(syncCtx));
            syncCtx.Adapter = adapter;
            /* KMDOD MUST report DXGK_INTERRUPT_DISPLAYONLY_VSYNC (not CRTC_VSYNC) */
            syncCtx.Notify.InterruptType                  = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
            syncCtx.Notify.DisplayOnlyVsync.VidPnTargetId = cid;

            /* WDDM requires DxgkCbNotifyInterrupt at DIRQL via DxgkCbSynchronizeExecution
             * whenever an interrupt object is connected (prevents BugCheck 0x119). */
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
                    anyNotified = TRUE;
                }
            }
        }
        if (anyNotified && adapter->DxgkInterface.DxgkCbNotifyDpc != NULL) {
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
    for (ULONG s = 0u; s < AGX_KMDOD_MAX_VIEWS; ++s) {
        adapter->SourceToTarget[s] = D3DDDI_ID_UNINITIALIZED;
    }
    adapter->SourceToTarget[AGX_TARGET_INTERNAL_EDP] = AGX_KMDOD_PANEL_CHILD_UID;
    for (ULONG c = 0u; c < AGX_KMDOD_MAX_CHILDREN; ++c) {
        adapter->Children[c].ChildUid      = c;
        adapter->Children[c].BoundSourceId = D3DDDI_ID_UNINITIALIZED;
        adapter->Children[c].InterfaceTech = (c == AGX_KMDOD_PANEL_CHILD_UID)
                                                 ? D3DKMDT_VOT_INTERNAL
                                                 : D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
        adapter->Children[c].HpdAwareness  = (c == AGX_KMDOD_PANEL_CHILD_UID)
                                                 ? HpdAwarenessAlwaysConnected
                                                 : HpdAwarenessInterruptible;
    }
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
    } else if (adapter->HwProfile->id == AGX_PROFILE_G16G_T8132) {
        adapter->StartFlags |= AGX_START_FLAG_SOC_T8132;
    }
    adapter->StartFlags |= AGX_START_FLAG_MULTI_CHILD;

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
    BOOLEAN regRefreshOverride = FALSE;
    if (AgxReadRegDword(&adapter->DeviceInfo.DeviceRegistryPath,
                        L"TargetRefreshHz", &regVal) &&
        regVal >= AGX_DF_PROMOTION_MIN_HZ &&
        regVal <= AGX_DF_PROMOTION_MAX_HZ) {
        adapter->TargetRefreshHz = regVal;
        regRefreshOverride = TRUE;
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

    /* MacBook Air Liquid Retina panels (13.6" 2560x1664, 15.3" 2880x1864) are fixed 60 Hz,
     * whereas MacBook Pro XDR panels (14" 3024x1964, 16" 3456x2234) support 120 Hz ProMotion.
     * Keep M4 MacBook Air (Mac16,12 / Mac16,13) at native 60 Hz EDID & VSync pacing unless
     * explicitly overridden via the TargetRefreshHz registry value. */
    const BOOLEAN isFixed60HzAirPanel =
        ((adapter->PanelSurface.width == 2560u && adapter->PanelSurface.height == 1664u) ||
         (adapter->PanelSurface.width == 2880u && adapter->PanelSurface.height == 1864u))
            ? TRUE
            : FALSE;
    const BOOLEAN panelPromotion120Hz =
        (agx_hw_profile_has_cap(adapter->HwProfile, AGX_CAP_PROMOTION_120HZ) &&
         !isFixed60HzAirPanel)
            ? TRUE
            : FALSE;
    if (!regRefreshOverride && !panelPromotion120Hz) {
        adapter->TargetRefreshHz = AGX_PANEL_DEFAULT_HZ;
    }

    /* Synthesize checksum-verified 128-byte EDID v1.4 matching active Retina panel geometry */
    const uint32_t panelEdidHz = (panelPromotion120Hz || regRefreshOverride)
                                     ? adapter->TargetRefreshHz
                                     : AGX_PANEL_DEFAULT_HZ;
    adapter->EdidValid = agx_edid_build_retina(
        adapter->PanelSurface.width,
        adapter->PanelSurface.height,
        panelEdidHz,
        adapter->PanelEdid) ? TRUE : FALSE;

    adapter->ActiveSrcWidth  = adapter->PanelSurface.width;
    adapter->ActiveSrcHeight = adapter->PanelSurface.height;
    adapter->ActiveScaling   = D3DKMDT_VPPS_IDENTITY;
    adapter->ActiveRotation  = D3DKMDT_VPPR_IDENTITY;
    adapter->VidPnActive     = TRUE;

    /* Initialize per-child state table (Child 0: built-in disp0; Children 1..3: dcpext0..2).
     * External children start strictly disconnected so single-panel default stays 0 -> 0. */
    {
        PAGX_KMDOD_CHILD_STATE c0 = &adapter->Children[AGX_KMDOD_PANEL_CHILD_UID];
        c0->ChildUid        = AGX_KMDOD_PANEL_CHILD_UID;
        c0->InterfaceTech   = D3DKMDT_VOT_INTERNAL;
        c0->HpdAwareness    = HpdAwarenessAlwaysConnected;
        c0->Surface         = adapter->PanelSurface;
        c0->FbPhysBase      = adapter->PanelPhysBase;
        c0->FbMappedBytes   = adapter->PanelMappedBytes;
        c0->FbVirtBase      = adapter->PanelVirtBase;
        RtlCopyMemory(c0->Edid, adapter->PanelEdid, AGX_EDID_BLOCK_SIZE);
        c0->EdidValid       = adapter->EdidValid;
        c0->Connected       = TRUE;
        c0->Visible         = TRUE;
        c0->VidPnActive     = TRUE;
        c0->VrrSupported    = panelPromotion120Hz;
        c0->HdrSupported    = agx_hw_profile_has_cap(adapter->HwProfile, AGX_CAP_HDR10_PQ)
                                  ? TRUE : FALSE;
        c0->HdrActive       = FALSE;
        c0->NativeWidth     = adapter->PanelSurface.width;
        c0->NativeHeight    = adapter->PanelSurface.height;
        c0->NativeRefreshHz = adapter->TargetRefreshHz;
        c0->ActiveSrcWidth  = adapter->PanelSurface.width;
        c0->ActiveSrcHeight = adapter->PanelSurface.height;
        c0->ActiveScaling   = D3DKMDT_VPPS_IDENTITY;
        c0->ActiveRotation  = D3DKMDT_VPPR_IDENTITY;
        c0->BoundSourceId   = AGX_TARGET_INTERNAL_EDP;

        for (ULONG cid = 1u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
            PAGX_KMDOD_CHILD_STATE ext = &adapter->Children[cid];
            RtlZeroMemory(ext, sizeof(*ext));
            ext->ChildUid      = cid;
            ext->InterfaceTech = D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
            ext->HpdAwareness  = HpdAwarenessInterruptible;
            ext->Connected     = FALSE;
            ext->Visible       = FALSE;
            ext->VidPnActive   = FALSE;
            ext->EdidValid     = FALSE;
            ext->BoundSourceId = D3DDDI_ID_UNINITIALIZED;
        }
        for (ULONG s = 0u; s < AGX_KMDOD_MAX_VIEWS; ++s) {
            adapter->SourceToTarget[s] = D3DDDI_ID_UNINITIALIZED;
        }
        adapter->SourceToTarget[AGX_TARGET_INTERNAL_EDP] = AGX_KMDOD_PANEL_CHILD_UID;
        adapter->ConnectedChildCount = 1u;
    }

    /* Initialize DirectFlip / ProMotion VRR swapchain & WDDM controller */
    agx_df_panel_config_t panelCfg;
    RtlZeroMemory(&panelCfg, sizeof(panelCfg));
    panelCfg.width              = adapter->PanelSurface.width;
    panelCfg.height             = adapter->PanelSurface.height;
    panelCfg.stride_bytes       = adapter->PanelSurface.stride_bytes;
    panelCfg.native_format      = adapter->PanelFormat;
    panelCfg.min_refresh_hz     = AGX_DF_PROMOTION_MIN_HZ;
    panelCfg.max_refresh_hz     = (panelPromotion120Hz ||
                                   (regRefreshOverride &&
                                    adapter->TargetRefreshHz > AGX_PANEL_DEFAULT_HZ))
                                      ? AGX_DF_PROMOTION_MAX_HZ
                                      : AGX_PANEL_DEFAULT_HZ;
    panelCfg.initial_refresh_hz = adapter->TargetRefreshHz;
    panelCfg.vrr_enabled        = (panelPromotion120Hz != FALSE);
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

    for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
        adapter->TargetVisible[cid] = (cid == AGX_TARGET_INTERNAL_EDP) ? TRUE : FALSE;
    }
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
        adapter->ConnectedChildCount = 0u;
        for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
            adapter->TargetVisible[cid]       = FALSE;
            adapter->Children[cid].Visible     = FALSE;
            adapter->Children[cid].VidPnActive = FALSE;
            adapter->Children[cid].EdidValid   = FALSE;
            adapter->Children[cid].HdrActive   = FALSE;
            if (cid != AGX_KMDOD_PANEL_CHILD_UID) {
                adapter->Children[cid].Connected     = FALSE;
                adapter->Children[cid].BoundSourceId = D3DDDI_ID_UNINITIALIZED;
            }
        }
        for (ULONG s = 0u; s < AGX_KMDOD_MAX_VIEWS; ++s) {
            adapter->SourceToTarget[s] = D3DDDI_ID_UNINITIALIZED;
        }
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
        BOOLEAN anyNotified = FALSE;
        for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
            if (!AgxIsChildConnected(adapter, cid) || !adapter->Children[cid].VidPnActive) {
                continue;
            }
            DXGKARGCB_NOTIFY_INTERRUPT_DATA notify;
            RtlZeroMemory(&notify, sizeof(notify));
            notify.InterruptType                  = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
            notify.DisplayOnlyVsync.VidPnTargetId = cid;
            if (adapter->DxgkInterface.DxgkCbNotifyInterrupt != NULL) {
                adapter->DxgkInterface.DxgkCbNotifyInterrupt(
                    adapter->DxgkInterface.DeviceHandle, &notify);
                anyNotified = TRUE;
            }
        }

        if (anyNotified) {
            InterlockedExchange(&adapter->PendingVsyncDpc, 1);
            if (adapter->DxgkInterface.DxgkCbQueueDpc != NULL) {
                adapter->DxgkInterface.DxgkCbQueueDpc(adapter->DxgkInterface.DeviceHandle);
            }
            return TRUE;
        }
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

    /* Target 0: Built-in Apple DCP Retina/ProMotion eDP panel (disp0/dcp, always connected).
     * Targets 1..3: External DP/HDMI outputs (dcpext0..2, HpdAwarenessInterruptible; start
     * disconnected so single built-in panel default remains clean 0 -> 0 until HPD connect). */
    for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
        const BOOLEAN isInternal = (cid == AGX_KMDOD_PANEL_CHILD_UID) ? TRUE : FALSE;
        D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY tech = isInternal
                                                   ? D3DKMDT_VOT_INTERNAL
                                                   : D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
        if (adapter != NULL && !isInternal &&
            (adapter->Children[cid].InterfaceTech == D3DKMDT_VOT_DISPLAYPORT_EXTERNAL ||
             adapter->Children[cid].InterfaceTech == D3DKMDT_VOT_HDMI)) {
            tech = adapter->Children[cid].InterfaceTech;
        }
        ChildRelations[cid].ChildDeviceType = TypeVideoOutput;
        ChildRelations[cid].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = tech;
        ChildRelations[cid].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
            D3DKMDT_MOA_NONE;
        ChildRelations[cid].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
        ChildRelations[cid].ChildCapabilities.HpdAwareness =
            isInternal ? HpdAwarenessAlwaysConnected : HpdAwarenessInterruptible;
        ChildRelations[cid].AcpiUid  = 0u;
        ChildRelations[cid].ChildUid = cid;
    }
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

    if (ChildStatus->ChildUid < AGX_KMDOD_MAX_CHILDREN) {
        switch (ChildStatus->Type) {
            case StatusConnection:
                ChildStatus->HotPlug.Connected =
                    AgxIsChildConnected(adapter, ChildStatus->ChildUid);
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
    /* Fail-closed for invalid child UIDs, disconnected external outputs, or missing EDID */
    if (ChildUid >= AGX_KMDOD_MAX_CHILDREN ||
        !AgxIsChildConnected(adapter, ChildUid) ||
        !adapter->Children[ChildUid].EdidValid) {
        return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_QUERY_DEVICE_DESC);

    /* Base 128-byte EDID v1.4 block for Target 0 (Retina panel) or Targets 1..3 (dcpext0..2);
     * handle any valid offset < 128 matching viogpudo / WDK contract. */
    if (DeviceDescriptor->DescriptorOffset < AGX_EDID_BLOCK_SIZE) {
        const ULONG avail   = AGX_EDID_BLOCK_SIZE - DeviceDescriptor->DescriptorOffset;
        const ULONG copyLen =
            (DeviceDescriptor->DescriptorLength < avail)
                ? DeviceDescriptor->DescriptorLength
                : avail;
        RtlCopyMemory(DeviceDescriptor->DescriptorBuffer,
                      adapter->Children[ChildUid].Edid + DeviceDescriptor->DescriptorOffset,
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
        if ((enterD0 && prevState == PowerDeviceD3) || !enterD0) {
            adapter->SourceVisible = FALSE;
            for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
                adapter->TargetVisible[cid]   = FALSE;
                adapter->Children[cid].Visible = FALSE;
            }
        }

        if (enterD0) {
            ExAcquireFastMutex(&adapter->DrmBridgeLock);
            adapter->PowerState = DevicePowerState;
            ExReleaseFastMutex(&adapter->DrmBridgeLock);
            AgxKmdodSyncVsyncTimer(adapter);
        }
    } else if (HardwareUid < AGX_KMDOD_MAX_CHILDREN) {
        if (DevicePowerState != PowerDeviceD0) {
            adapter->TargetVisible[HardwareUid]   = FALSE;
            adapter->Children[HardwareUid].Visible = FALSE;
            if (HardwareUid == AGX_KMDOD_PANEL_CHILD_UID) {
                adapter->SourceVisible = FALSE;
            }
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

NTSTATUS APIENTRY AgxKmdodNotifyTargetHotplug(
    _In_ PVOID                           MiniportDeviceContext,
    _In_ ULONG                           ChildUid,
    _In_ BOOLEAN                         Connected,
    _In_ D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY InterfaceTech,
    _In_ ULONG                           Width,
    _In_ ULONG                           Height,
    _In_ ULONG                           RefreshHz,
    _In_ BOOLEAN                         VrrSupported,
    _In_ BOOLEAN                         HdrSupported)
{
    PAGX_KMDOD_ADAPTER adapter = (PAGX_KMDOD_ADAPTER)MiniportDeviceContext;
    if (adapter == NULL || !adapter->WddmCtrl.initialized ||
        ChildUid == AGX_KMDOD_PANEL_CHILD_UID || ChildUid >= AGX_KMDOD_MAX_CHILDREN) {
        return STATUS_INVALID_PARAMETER;
    }

    const BOOLEAN isHdmi = (InterfaceTech == D3DKMDT_VOT_HDMI) ? TRUE : FALSE;
    const agx_wddm_target_kind_t kind = isHdmi
                                            ? AGX_TARGET_KIND_EXTERNAL_HDMI
                                            : AGX_TARGET_KIND_EXTERNAL_DP;

    if (!agx_wddm_notify_target_hotplug(&adapter->WddmCtrl,
                                        ChildUid,
                                        Connected != FALSE,
                                        kind,
                                        Width,
                                        Height,
                                        RefreshHz,
                                        VrrSupported != FALSE,
                                        HdrSupported != FALSE)) {
        return STATUS_INVALID_PARAMETER;
    }

    PAGX_KMDOD_CHILD_STATE child = &adapter->Children[ChildUid];
    if (Connected) {
        const uint32_t minVrrHz = VrrSupported ? AGX_EXT_DP_MIN_HZ : RefreshHz;
        child->InterfaceTech   = isHdmi ? D3DKMDT_VOT_HDMI : D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
        child->EdidValid       = agx_edid_build_external(ChildUid - 1u,
                                                         Width,
                                                         Height,
                                                         RefreshHz,
                                                         minVrrHz,
                                                         isHdmi != FALSE,
                                                         HdrSupported != FALSE,
                                                         child->Edid)
                                     ? TRUE
                                     : FALSE;
        child->Connected       = TRUE;
        child->NativeWidth     = Width;
        child->NativeHeight    = Height;
        child->NativeRefreshHz = RefreshHz;
        child->VrrSupported    = VrrSupported;
        child->HdrSupported    = HdrSupported;
        child->HdrActive       = FALSE;
        child->ActiveSrcWidth  = Width;
        child->ActiveSrcHeight = Height;
        child->ActiveScaling   = D3DKMDT_VPPS_IDENTITY;
        child->ActiveRotation  = D3DKMDT_VPPR_IDENTITY;
    } else {
        /* Disconnecting an external child leaves Target 0 and other children 100% untouched */
        child->Connected       = FALSE;
        child->Visible         = FALSE;
        child->VidPnActive     = FALSE;
        child->EdidValid       = FALSE;
        child->VrrSupported    = FALSE;
        child->HdrSupported    = FALSE;
        child->HdrActive       = FALSE;
        child->NativeWidth     = 0u;
        child->NativeHeight    = 0u;
        child->NativeRefreshHz = 0u;
        child->ActiveSrcWidth  = 0u;
        child->ActiveSrcHeight = 0u;
        child->BoundSourceId   = D3DDDI_ID_UNINITIALIZED;
        adapter->TargetVisible[ChildUid] = FALSE;
        AgxUnmapChildFramebuffer(adapter, ChildUid);
        for (ULONG s = 0u; s < AGX_KMDOD_MAX_VIEWS; ++s) {
            if (adapter->SourceToTarget[s] == ChildUid) {
                adapter->SourceToTarget[s] = D3DDDI_ID_UNINITIALIZED;
            }
        }
    }

    adapter->ConnectedChildCount = agx_wddm_get_connected_target_count(&adapter->WddmCtrl);

    if (adapter->Started &&
        adapter->DxgkInterface.DxgkCbIndicateChildStatus != NULL) {
        DXGK_CHILD_STATUS childStatus;
        RtlZeroMemory(&childStatus, sizeof(childStatus));
        childStatus.Type              = StatusConnection;
        childStatus.ChildUid          = ChildUid;
        childStatus.HotPlug.Connected = Connected;
        return adapter->DxgkInterface.DxgkCbIndicateChildStatus(
            adapter->DxgkInterface.DeviceHandle, &childStatus);
    }

    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY AgxKmdodNotifyExternalDisplayHotplug(
    _In_ PVOID   MiniportDeviceContext,
    _In_ BOOLEAN Connected,
    _In_ ULONG   Width,
    _In_ ULONG   Height,
    _In_ ULONG   RefreshHz)
{
    return AgxKmdodNotifyTargetHotplug(
        MiniportDeviceContext,
        AGX_KMDOD_EXTDP0_CHILD_UID,
        Connected,
        D3DKMDT_VOT_DISPLAYPORT_EXTERNAL,
        Width,
        Height,
        RefreshHz,
        FALSE,
        FALSE);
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

/* Standard 16:9 scaled modes for external DP/HDMI monitors (dcpext0..2) */
static const AGX_SCALED_MODE_ENTRY k_agx_scaled_modes_16_9[] = {
    { 3840u, 2160u },
    { 2560u, 1440u },
    { 1920u, 1080u },
    { 1600u,  900u },
    { 1280u,  720u }
};

/* Additional standard Windows fallback source modes (Safe Mode / OOBE / WinRE, bdd_dmm.cxx) */
static const AGX_SCALED_MODE_ENTRY k_agx_fallback_source_modes[] = {
    { 1024u,  768u },
    {  800u,  600u }
};

static BOOLEAN AgxGetChildNativeGeometry(
    _In_  const AGX_KMDOD_ADAPTER        *Adapter,
    _In_  D3DDDI_VIDEO_PRESENT_TARGET_ID  TargetId,
    _Out_ UINT                           *OutWidth,
    _Out_ UINT                           *OutHeight,
    _Out_ UINT                           *OutStrideBytes,
    _Out_ UINT                           *OutRefreshHz,
    _Out_ BOOLEAN                        *OutVrrSupported,
    _Out_ BOOLEAN                        *OutHdrSupported)
{
    if (Adapter == NULL || TargetId >= AGX_KMDOD_MAX_CHILDREN ||
        !AgxIsChildConnected(Adapter, TargetId)) {
        return FALSE;
    }

    const AGX_KMDOD_CHILD_STATE *child = &Adapter->Children[TargetId];
    UINT w = 0u;
    UINT h = 0u;
    UINT stride = 0u;

    if (TargetId == AGX_KMDOD_PANEL_CHILD_UID) {
        w = (Adapter->PanelSurface.width > 0u)
                ? Adapter->PanelSurface.width
                : ((child->NativeWidth > 0u) ? child->NativeWidth : AGX_PANEL_DEFAULT_WIDTH);
        h = (Adapter->PanelSurface.height > 0u)
                ? Adapter->PanelSurface.height
                : ((child->NativeHeight > 0u) ? child->NativeHeight : AGX_PANEL_DEFAULT_HEIGHT);
        stride = (Adapter->PanelSurface.stride_bytes >= w * 4u)
                     ? Adapter->PanelSurface.stride_bytes
                     : (w * 4u);
    } else {
        w = child->NativeWidth;
        h = child->NativeHeight;
        if (w == 0u || h == 0u) {
            return FALSE;
        }
        stride = (child->Surface.stride_bytes >= w * 4u)
                     ? child->Surface.stride_bytes
                     : (w * 4u);
    }

    UINT hz = child->NativeRefreshHz;
    if (hz < AGX_EXT_DP_MIN_HZ || hz > AGX_EXT_DP_MAX_HZ) {
        hz = (TargetId == AGX_KMDOD_PANEL_CHILD_UID &&
              Adapter->TargetRefreshHz >= AGX_EXT_DP_MIN_HZ &&
              Adapter->TargetRefreshHz <= AGX_EXT_DP_MAX_HZ)
                 ? (UINT)Adapter->TargetRefreshHz
                 : AGX_EXT_DP_DEFAULT_HZ;
    }

    *OutWidth        = w;
    *OutHeight       = h;
    *OutStrideBytes  = stride;
    *OutRefreshHz    = hz;
    *OutVrrSupported = child->VrrSupported;
    *OutHdrSupported = child->HdrSupported;
    return TRUE;
}

static VOID AgxPopulateVideoSignalInfo(
    _In_  const AGX_KMDOD_ADAPTER  *Adapter,
    _Out_ D3DKMDT_VIDEO_SIGNAL_INFO *SignalInfo,
    _In_  UINT                       Width,
    _In_  UINT                       Height,
    _In_  UINT                       RefreshHz)
{
    /* Per Microsoft WDK ("Saving Energy with VSync Control", bdd_dmm.cxx, viogpudo):
     * A KMDOD without hardware VSync IRQ MUST report D3DKMDT_FREQUENCY_NOTSPECIFIED
     * for VSyncFreq, HSyncFreq, and PixelRate and TotalSize == ActiveSize so dxgkrnl
     * simulates VSync cleanly. When a real hardware DCP VSync IRQ is active, report
     * exact integer refresh timings (including 120 Hz ProMotion / VRR). */
    RtlZeroMemory(SignalInfo, sizeof(*SignalInfo));
    SignalInfo->VideoStandard    = D3DKMDT_VSS_OTHER;
    SignalInfo->TotalSize.cx     = Width;
    SignalInfo->TotalSize.cy     = Height;
    SignalInfo->ActiveSize.cx    = Width;
    SignalInfo->ActiveSize.cy    = Height;
    SignalInfo->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;

    if (Adapter != NULL && Adapter->HasHardwareVsyncIrq &&
        RefreshHz >= AGX_EXT_DP_MIN_HZ && RefreshHz <= AGX_EXT_DP_MAX_HZ) {
        SignalInfo->VSyncFreq.Numerator   = RefreshHz;
        SignalInfo->VSyncFreq.Denominator = 1u;
        SignalInfo->HSyncFreq.Numerator   = RefreshHz * Height;
        SignalInfo->HSyncFreq.Denominator = 1u;
        SignalInfo->PixelRate             =
            (SIZE_T)((ULONGLONG)Width * (ULONGLONG)Height * (ULONGLONG)RefreshHz);
    } else {
        SignalInfo->VSyncFreq.Numerator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        SignalInfo->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        SignalInfo->HSyncFreq.Numerator   = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        SignalInfo->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        SignalInfo->PixelRate             = (SIZE_T)D3DKMDT_FREQUENCY_NOTSPECIFIED;
    }
}

static NTSTATUS AgxIsVidPnPathFieldsValid(
    _In_ const AGX_KMDOD_ADAPTER          *Adapter,
    _In_ CONST D3DKMDT_VIDPN_PRESENT_PATH *Path)
{
    PAGED_CODE();

    if (Adapter == NULL || Path == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Path->VidPnSourceId >= AGX_KMDOD_MAX_VIEWS) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (Path->VidPnTargetId >= AGX_KMDOD_MAX_CHILDREN ||
        !AgxIsChildConnected(Adapter, Path->VidPnTargetId)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    /* Keep single built-in panel default clean (0 -> 0) when no external display is attached */
    if (Adapter->ConnectedChildCount <= 1u) {
        if (Path->VidPnSourceId != AGX_KMDOD_PANEL_CHILD_UID) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
        }
        if (Path->VidPnTargetId != AGX_KMDOD_PANEL_CHILD_UID) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
        }
    }
    if (Adapter->WddmCtrl.initialized &&
        !agx_wddm_validate_vidpn_path(&Adapter->WddmCtrl,
                                      Path->VidPnSourceId,
                                      Path->VidPnTargetId)) {
        return STATUS_GRAPHICS_VIDPN_TOPOLOGY_NOT_SUPPORTED;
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
    _In_ const AGX_KMDOD_ADAPTER          *Adapter,
    _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID    TargetId,
    _In_ CONST D3DKMDT_VIDPN_SOURCE_MODE  *SourceMode)
{
    PAGED_CODE();

    UINT nativeW = 0u;
    UINT nativeH = 0u;
    UINT nativeStride = 0u;
    UINT nativeHz = 0u;
    BOOLEAN vrrSupported = FALSE;
    BOOLEAN hdrSupported = FALSE;

    if (!AgxGetChildNativeGeometry(Adapter, TargetId, &nativeW, &nativeH,
                                   &nativeStride, &nativeHz,
                                   &vrrSupported, &hdrSupported)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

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

    const D3DDDIFORMAT fmt = SourceMode->Format.Graphics.PixelFormat;
    const BOOLEAN isSdrFmt = (fmt == D3DDDIFMT_A8R8G8B8 || fmt == D3DDDIFMT_X8R8G8B8)
                                 ? TRUE
                                 : FALSE;
    const BOOLEAN isHdrFmt = (fmt == D3DDDIFMT_A2R10G10B10 || fmt == D3DDDIFMT_A2B10G10R10)
                                 ? TRUE
                                 : FALSE;
    if (!isSdrFmt && !(hdrSupported && isHdrFmt)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }

    if (SourceMode->Format.Graphics.PrimSurfSize.cx == 0u ||
        SourceMode->Format.Graphics.PrimSurfSize.cy == 0u ||
        SourceMode->Format.Graphics.PrimSurfSize.cx > nativeW ||
        SourceMode->Format.Graphics.PrimSurfSize.cy > nativeH) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxAddOneSourceMode(
    _In_ CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetIf,
    _In_ D3DKMDT_HVIDPNSOURCEMODESET              hSourceModeSet,
    _In_ UINT                                     Width,
    _In_ UINT                                     Height,
    _In_ UINT                                     StrideBytes,
    _In_ D3DDDIFORMAT                             PixelFormat)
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
    modeInfo->Format.Graphics.PixelFormat          = PixelFormat;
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
    _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID           TargetId,
    _In_ CONST DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetIf,
    _In_ D3DKMDT_HVIDPNSOURCEMODESET              hSourceModeSet)
{
    PAGED_CODE();

    UINT nativeW = 0u;
    UINT nativeH = 0u;
    UINT nativeStride = 0u;
    UINT nativeHz = 0u;
    BOOLEAN vrrSupported = FALSE;
    BOOLEAN hdrSupported = FALSE;

    if (!AgxGetChildNativeGeometry(Adapter, TargetId, &nativeW, &nativeH,
                                   &nativeStride, &nativeHz,
                                   &vrrSupported, &hdrSupported)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    NTSTATUS status = AgxAddOneSourceMode(
        SourceModeSetIf, hSourceModeSet, nativeW, nativeH, nativeStride, D3DDDIFMT_A8R8G8B8);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Advertise 10-bit HDR10/PQ scanout source mode when target supports HDR */
    if (hdrSupported) {
        status = AgxAddOneSourceMode(
            SourceModeSetIf, hSourceModeSet, nativeW, nativeH, nativeStride, D3DDDIFMT_A2B10G10R10);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    if (TargetId != AGX_KMDOD_PANEL_CHILD_UID) {
        const UINT modeCount169 = (UINT)(sizeof(k_agx_scaled_modes_16_9) /
                                         sizeof(k_agx_scaled_modes_16_9[0]));
        for (UINT i = 0u; i < modeCount169; ++i) {
            const UINT w = k_agx_scaled_modes_16_9[i].Width;
            const UINT h = k_agx_scaled_modes_16_9[i].Height;
            if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
                status = AgxAddOneSourceMode(
                    SourceModeSetIf, hSourceModeSet, w, h, w * 4u, D3DDDIFMT_A8R8G8B8);
                if (!NT_SUCCESS(status)) {
                    return status;
                }
            }
        }
    }

    const UINT modeCount = (UINT)(sizeof(k_agx_scaled_modes_16_10) /
                                  sizeof(k_agx_scaled_modes_16_10[0]));
    for (UINT i = 0u; i < modeCount; ++i) {
        const UINT w = k_agx_scaled_modes_16_10[i].Width;
        const UINT h = k_agx_scaled_modes_16_10[i].Height;
        if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
            status = AgxAddOneSourceMode(
                SourceModeSetIf, hSourceModeSet, w, h, w * 4u, D3DDDIFMT_A8R8G8B8);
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
            status = AgxAddOneSourceMode(
                SourceModeSetIf, hSourceModeSet, w, h, w * 4u, D3DDDIFMT_A8R8G8B8);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxAddOneTargetMode(
    _In_ const AGX_KMDOD_ADAPTER                 *Adapter,
    _In_ CONST DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetIf,
    _In_ D3DKMDT_HVIDPNTARGETMODESET              hTargetModeSet,
    _In_ UINT                                     Width,
    _In_ UINT                                     Height,
    _In_ UINT                                     RefreshHz,
    _In_ BOOLEAN                                  Preferred)
{
    PAGED_CODE();

    D3DKMDT_VIDPN_TARGET_MODE *modeInfo = NULL;
    NTSTATUS status = TargetModeSetIf->pfnCreateNewModeInfo(hTargetModeSet, &modeInfo);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    AgxPopulateVideoSignalInfo(Adapter, &modeInfo->VideoSignalInfo, Width, Height, RefreshHz);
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
    _In_     D3DDDI_VIDEO_PRESENT_TARGET_ID           TargetId,
    _In_     CONST DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetIf,
    _In_     D3DKMDT_HVIDPNTARGETMODESET              hTargetModeSet,
    _In_opt_ CONST D3DKMDT_VIDPN_SOURCE_MODE         *PinnedSourceMode)
{
    PAGED_CODE();

    UINT nativeW = 0u;
    UINT nativeH = 0u;
    UINT nativeStride = 0u;
    UINT nativeHz = 0u;
    BOOLEAN vrrSupported = FALSE;
    BOOLEAN hdrSupported = FALSE;

    if (!AgxGetChildNativeGeometry(Adapter, TargetId, &nativeW, &nativeH,
                                   &nativeStride, &nativeHz,
                                   &vrrSupported, &hdrSupported)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    const UINT minW = (PinnedSourceMode != NULL && PinnedSourceMode->Type == D3DKMDT_RMT_GRAPHICS)
                          ? PinnedSourceMode->Format.Graphics.PrimSurfSize.cx
                          : 0u;
    const UINT minH = (PinnedSourceMode != NULL && PinnedSourceMode->Type == D3DKMDT_RMT_GRAPHICS)
                          ? PinnedSourceMode->Format.Graphics.PrimSurfSize.cy
                          : 0u;

    NTSTATUS status = AgxAddOneTargetMode(
        Adapter, TargetModeSetIf, hTargetModeSet, nativeW, nativeH, nativeHz, TRUE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* For ProMotion / VRR (>60 Hz) hardware-VSync targets, also advertise 60 Hz fallback */
    if (Adapter->HasHardwareVsyncIrq && vrrSupported && nativeHz > AGX_EXT_DP_DEFAULT_HZ) {
        status = AgxAddOneTargetMode(
            Adapter, TargetModeSetIf, hTargetModeSet,
            nativeW, nativeH, AGX_EXT_DP_DEFAULT_HZ, FALSE);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    if (TargetId != AGX_KMDOD_PANEL_CHILD_UID) {
        const UINT modeCount169 = (UINT)(sizeof(k_agx_scaled_modes_16_9) /
                                         sizeof(k_agx_scaled_modes_16_9[0]));
        for (UINT i = 0u; i < modeCount169; ++i) {
            const UINT w = k_agx_scaled_modes_16_9[i].Width;
            const UINT h = k_agx_scaled_modes_16_9[i].Height;
            if (w <= nativeW && h <= nativeH &&
                w >= minW && h >= minH &&
                (w != nativeW || h != nativeH)) {
                status = AgxAddOneTargetMode(
                    Adapter, TargetModeSetIf, hTargetModeSet, w, h, nativeHz, FALSE);
                if (!NT_SUCCESS(status)) {
                    return status;
                }
            }
        }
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
                Adapter, TargetModeSetIf, hTargetModeSet, w, h, nativeHz, FALSE);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxAddOneMonitorMode(
    _In_ const AGX_KMDOD_ADAPTER             *Adapter,
    _In_ CONST DXGKARG_RECOMMENDMONITORMODES *RecommendMonitorModes,
    _In_ UINT                                 Width,
    _In_ UINT                                 Height,
    _In_ UINT                                 RefreshHz,
    _In_ BOOLEAN                              HdrSupported,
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

    AgxPopulateVideoSignalInfo(Adapter, &monMode->VideoSignalInfo, Width, Height, RefreshHz);
    monMode->Origin     = D3DKMDT_MCO_DRIVER;
    monMode->Preference = Preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
    monMode->ColorBasis = D3DKMDT_CB_SRGB;
    if (HdrSupported) {
        monMode->ColorCoeffDynamicRanges.FirstChannel  = 10u;
        monMode->ColorCoeffDynamicRanges.SecondChannel = 10u;
        monMode->ColorCoeffDynamicRanges.ThirdChannel  = 10u;
        monMode->ColorCoeffDynamicRanges.FourthChannel = 2u;
    } else {
        monMode->ColorCoeffDynamicRanges.FirstChannel  = 8u;
        monMode->ColorCoeffDynamicRanges.SecondChannel = 8u;
        monMode->ColorCoeffDynamicRanges.ThirdChannel  = 8u;
        monMode->ColorCoeffDynamicRanges.FourthChannel = 8u;
    }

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
    if (numPaths > AGX_KMDOD_MAX_CHILDREN ||
        (adapter->ConnectedChildCount > 0u && numPaths > adapter->ConnectedChildCount)) {
        return STATUS_SUCCESS;
    }

    /* Validate all source -> target paths: strict 1:1 non-cloning bijection, fail-closed
     * on disconnected external children or out-of-range IDs, and enforce clean 0 -> 0
     * topology whenever only the built-in panel is connected. */
    BOOLEAN sourceSeen[AGX_KMDOD_MAX_VIEWS];
    BOOLEAN targetSeen[AGX_KMDOD_MAX_CHILDREN];
    RtlZeroMemory(sourceSeen, sizeof(sourceSeen));
    RtlZeroMemory(targetSeen, sizeof(targetSeen));

    CONST D3DKMDT_VIDPN_PRESENT_PATH *pPath = NULL;
    CONST D3DKMDT_VIDPN_PRESENT_PATH *pPrev = NULL;
    SIZE_T seenPaths = 0u;
    BOOLEAN allValid = TRUE;

    status = pVidPnTopologyInterface->pfnAcquireFirstPathInfo(hVidPnTopology, &pPath);
    if (status == STATUS_GRAPHICS_DATASET_IS_EMPTY ||
        status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
        return status;
    }

    while (status != STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET &&
           status != STATUS_GRAPHICS_DATASET_IS_EMPTY &&
           pPath != NULL) {
        const D3DDDI_VIDEO_PRESENT_SOURCE_ID srcId = pPath->VidPnSourceId;
        const D3DDDI_VIDEO_PRESENT_TARGET_ID tgtId = pPath->VidPnTargetId;

        if (srcId >= AGX_KMDOD_MAX_VIEWS ||
            tgtId >= AGX_KMDOD_MAX_CHILDREN ||
            !AgxIsChildConnected(adapter, tgtId) ||
            sourceSeen[srcId] ||
            targetSeen[tgtId]) {
            allValid = FALSE;
        } else if (adapter->ConnectedChildCount <= 1u &&
                   (srcId != AGX_KMDOD_PANEL_CHILD_UID ||
                    tgtId != AGX_KMDOD_PANEL_CHILD_UID)) {
            allValid = FALSE;
        } else if (adapter->WddmCtrl.initialized &&
                   !agx_wddm_validate_vidpn_path(&adapter->WddmCtrl, srcId, tgtId)) {
            allValid = FALSE;
        } else {
            sourceSeen[srcId] = TRUE;
            targetSeen[tgtId] = TRUE;
            seenPaths++;
        }

        if (!allValid) {
            (void)pVidPnTopologyInterface->pfnReleasePathInfo(hVidPnTopology, pPath);
            pPath = NULL;
            return STATUS_SUCCESS;
        }

        pPrev = pPath;
        pPath = NULL;
        status = pVidPnTopologyInterface->pfnAcquireNextPathInfo(
            hVidPnTopology, pPrev, &pPath);
        (void)pVidPnTopologyInterface->pfnReleasePathInfo(hVidPnTopology, pPrev);
        pPrev = NULL;

        if (status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
            status == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
            status = STATUS_SUCCESS;
            break;
        }
        if (!NT_SUCCESS(status)) {
            if (pPath != NULL) {
                (void)pVidPnTopologyInterface->pfnReleasePathInfo(hVidPnTopology, pPath);
            }
            AgxDiagRecordFailure(adapter, AGX_DDI_IS_SUPPORTED_VIDPN, status);
            return status;
        }
    }

    if (pPath != NULL) {
        (void)pVidPnTopologyInterface->pfnReleasePathInfo(hVidPnTopology, pPath);
    }

    if (allValid && seenPaths == numPaths) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
    }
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
        if (pVidPnPresentPath->VidPnSourceId >= AGX_KMDOD_MAX_VIEWS) {
            status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
            break;
        }
        if (pVidPnPresentPath->VidPnTargetId >= AGX_KMDOD_MAX_CHILDREN ||
            !AgxIsChildConnected(adapter, pVidPnPresentPath->VidPnTargetId)) {
            status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
            break;
        }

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
                    adapter,
                    pVidPnPresentPath->VidPnTargetId,
                    pVidPnSourceModeSetInterface,
                    hVidPnSourceModeSet);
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
                    pVidPnPresentPath->VidPnTargetId,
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
        D3DDDI_VIDEO_PRESENT_TARGET_ID tid = adapter->SourceToTarget[s];
        if (tid >= AGX_KMDOD_MAX_CHILDREN) {
            if (s == AGX_KMDOD_PANEL_CHILD_UID) {
                tid = AGX_KMDOD_PANEL_CHILD_UID;
            } else if (s < AGX_KMDOD_MAX_CHILDREN && AgxIsChildConnected(adapter, s)) {
                tid = s;
            } else {
                adapter->TargetVisible[s] = FALSE;
                continue;
            }
        }

        adapter->TargetVisible[tid]    = pSetVidPnSourceVisibility->Visible;
        adapter->Children[tid].Visible = pSetVidPnSourceVisibility->Visible;

        if (tid == AGX_KMDOD_PANEL_CHILD_UID) {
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
        } else if (!pSetVidPnSourceVisibility->Visible &&
                   adapter->Children[tid].Surface.base != NULL &&
                   adapter->Children[tid].FbMappedBytes > 0u) {
            RtlZeroMemory(adapter->Children[tid].Surface.base,
                          adapter->Children[tid].FbMappedBytes);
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
    BOOLEAN                                  committedTargets[AGX_KMDOD_MAX_CHILDREN];

    RtlZeroMemory(committedTargets, sizeof(committedTargets));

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
        for (ULONG cid = 0u; cid < AGX_KMDOD_MAX_CHILDREN; ++cid) {
            adapter->Children[cid].VidPnActive   = FALSE;
            adapter->Children[cid].BoundSourceId = D3DDDI_ID_UNINITIALIZED;
        }
        for (ULONG s = 0u; s < AGX_KMDOD_MAX_VIEWS; ++s) {
            adapter->SourceToTarget[s] = D3DDDI_ID_UNINITIALIZED;
        }
        status = STATUS_SUCCESS;
        goto CommitVidPnExit;
    }
    if (numPaths > AGX_KMDOD_MAX_CHILDREN) {
        status = STATUS_GRAPHICS_VIDPN_TOPOLOGY_NOT_SUPPORTED;
        goto CommitVidPnExit;
    }

    for (ULONG srcId = startSrc; srcId < endSrc; ++srcId) {
        SIZE_T numPathsFromSource = 0u;
        status = pVidPnTopologyInterface->pfnGetNumPathsFromSource(
            hVidPnTopology, srcId, &numPathsFromSource);
        if (status == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY || numPathsFromSource == 0u) {
            const D3DDDI_VIDEO_PRESENT_TARGET_ID prevT = adapter->SourceToTarget[srcId];
            if (prevT < AGX_KMDOD_MAX_CHILDREN) {
                adapter->Children[prevT].VidPnActive   = FALSE;
                adapter->Children[prevT].BoundSourceId = D3DDDI_ID_UNINITIALIZED;
                if (prevT == AGX_KMDOD_PANEL_CHILD_UID) {
                    adapter->VidPnActive = FALSE;
                }
            } else if (srcId == AGX_KMDOD_PANEL_CHILD_UID) {
                adapter->VidPnActive = FALSE;
            }
            adapter->SourceToTarget[srcId] = D3DDDI_ID_UNINITIALIZED;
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
        if (targetId >= AGX_KMDOD_MAX_CHILDREN ||
            !AgxIsChildConnected(adapter, targetId)) {
            status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
            goto CommitVidPnExit;
        }
        if (committedTargets[targetId]) {
            status = STATUS_GRAPHICS_VIDPN_TOPOLOGY_NOT_SUPPORTED;
            goto CommitVidPnExit;
        }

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
            adapter->Children[targetId].VidPnActive   = FALSE;
            adapter->Children[targetId].BoundSourceId = D3DDDI_ID_UNINITIALIZED;
            adapter->SourceToTarget[srcId]            = D3DDDI_ID_UNINITIALIZED;
            if (targetId == AGX_KMDOD_PANEL_CHILD_UID) {
                adapter->VidPnActive = FALSE;
            }
            (void)pVidPnInterface->pfnReleaseSourceModeSet(
                pCommitVidPn->hFunctionalVidPn, hVidPnSourceModeSet);
            hVidPnSourceModeSet = 0;
            continue;
        }

        status = AgxIsVidPnSourceModeFieldsValid(adapter, targetId, pPinnedSourceMode);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        status = pVidPnTopologyInterface->pfnAcquirePathInfo(
            hVidPnTopology, srcId, targetId, &pVidPnPresentPath);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        status = AgxIsVidPnPathFieldsValid(adapter, pVidPnPresentPath);
        if (!NT_SUCCESS(status)) {
            goto CommitVidPnExit;
        }

        /* Commit validated per-child mode state (preserving clean 0 -> 0 mirror on Child 0) */
        const UINT activeW = pPinnedSourceMode->Format.Graphics.PrimSurfSize.cx;
        const UINT activeH = pPinnedSourceMode->Format.Graphics.PrimSurfSize.cy;
        const D3DDDIFORMAT pixFmt = pPinnedSourceMode->Format.Graphics.PixelFormat;
        const BOOLEAN isHdrMode =
            (pixFmt == D3DDDIFMT_A2R10G10B10 || pixFmt == D3DDDIFMT_A2B10G10R10) ? TRUE : FALSE;

        PAGX_KMDOD_CHILD_STATE child = &adapter->Children[targetId];
        child->ActiveSrcWidth  = activeW;
        child->ActiveSrcHeight = activeH;
        child->ActiveScaling   = pVidPnPresentPath->ContentTransformation.Scaling;
        child->ActiveRotation  = pVidPnPresentPath->ContentTransformation.Rotation;
        child->VidPnActive     = TRUE;
        child->HdrActive       = isHdrMode;
        child->BoundSourceId   = srcId;

        adapter->SourceToTarget[srcId] = targetId;
        committedTargets[targetId]     = TRUE;

        if (adapter->WddmCtrl.initialized) {
            const UINT commitHz = (child->NativeRefreshHz >= AGX_EXT_DP_MIN_HZ)
                                      ? child->NativeRefreshHz
                                      : AGX_EXT_DP_DEFAULT_HZ;
            (void)agx_wddm_set_target_mode(&adapter->WddmCtrl,
                                           targetId,
                                           activeW,
                                           activeH,
                                           commitHz,
                                           isHdrMode != FALSE);
        }

        if (targetId == AGX_KMDOD_PANEL_CHILD_UID) {
            adapter->ActiveSrcWidth  = activeW;
            adapter->ActiveSrcHeight = activeH;
            adapter->ActiveScaling   = child->ActiveScaling;
            adapter->ActiveRotation  = child->ActiveRotation;
            adapter->VidPnActive     = TRUE;

            if (adapter->PanelSurface.base != NULL &&
                adapter->PanelMappedBytes > 0u &&
                (adapter->ActiveSrcWidth < adapter->PanelSurface.width ||
                 adapter->ActiveSrcHeight < adapter->PanelSurface.height)) {
                /* Clear framebuffer border area for centered scaled modes */
                RtlZeroMemory(adapter->PanelSurface.base, adapter->PanelMappedBytes);
            }
        } else if (child->Surface.base != NULL &&
                   child->FbMappedBytes > 0u &&
                   (activeW < child->Surface.width || activeH < child->Surface.height)) {
            RtlZeroMemory(child->Surface.base, child->FbMappedBytes);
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

    CONST D3DKMDT_VIDPN_PRESENT_PATH *pathInfo =
        &pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo;
    NTSTATUS status = AgxIsVidPnPathFieldsValid(adapter, pathInfo);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_UPDATE_ACTIVE_PATH, status);
        return status;
    }

    const D3DDDI_VIDEO_PRESENT_TARGET_ID targetId = pathInfo->VidPnTargetId;
    adapter->Children[targetId].ActiveScaling  = pathInfo->ContentTransformation.Scaling;
    adapter->Children[targetId].ActiveRotation = pathInfo->ContentTransformation.Rotation;
    if (targetId == AGX_KMDOD_PANEL_CHILD_UID) {
        adapter->ActiveScaling  = pathInfo->ContentTransformation.Scaling;
        adapter->ActiveRotation = pathInfo->ContentTransformation.Rotation;
    }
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

    const D3DDDI_VIDEO_PRESENT_TARGET_ID targetId =
        pRecommendMonitorModes->VideoPresentTargetId;
    UINT nativeW = 0u;
    UINT nativeH = 0u;
    UINT nativeStride = 0u;
    UINT nativeHz = 0u;
    BOOLEAN vrrSupported = FALSE;
    BOOLEAN hdrSupported = FALSE;

    if (!AgxGetChildNativeGeometry(adapter, targetId, &nativeW, &nativeH,
                                   &nativeStride, &nativeHz,
                                   &vrrSupported, &hdrSupported)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }

    AgxDiagTraceDdi(adapter, AGX_DDI_RECOMMEND_MON_MODES);

    /* 1. Preferred native mode (with ProMotion/VRR & 10-bit HDR capability where supported) */
    NTSTATUS status = AgxAddOneMonitorMode(
        adapter, pRecommendMonitorModes, nativeW, nativeH, nativeHz, hdrSupported, TRUE);
    if (!NT_SUCCESS(status)) {
        AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES, status);
        return status;
    }

    if (adapter->HasHardwareVsyncIrq && vrrSupported && nativeHz > AGX_EXT_DP_DEFAULT_HZ) {
        status = AgxAddOneMonitorMode(
            adapter, pRecommendMonitorModes, nativeW, nativeH,
            AGX_EXT_DP_DEFAULT_HZ, hdrSupported, FALSE);
        if (!NT_SUCCESS(status)) {
            AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES, status);
            return status;
        }
    }

    /* 2. Standard 16:9 scaled modes for external DP/HDMI monitors */
    if (targetId != AGX_KMDOD_PANEL_CHILD_UID) {
        const UINT modeCount169 = (UINT)(sizeof(k_agx_scaled_modes_16_9) /
                                         sizeof(k_agx_scaled_modes_16_9[0]));
        for (UINT i = 0u; i < modeCount169; ++i) {
            const UINT w = k_agx_scaled_modes_16_9[i].Width;
            const UINT h = k_agx_scaled_modes_16_9[i].Height;
            if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
                status = AgxAddOneMonitorMode(
                    adapter, pRecommendMonitorModes, w, h, nativeHz, hdrSupported, FALSE);
                if (!NT_SUCCESS(status)) {
                    AgxDiagRecordFailure(adapter, AGX_DDI_RECOMMEND_MON_MODES, status);
                    return status;
                }
            }
        }
    }

    /* 3. Clean 16:10 scaled modes (1920x1200, 1680x1050, 1440x900, 1280x800) */
    const UINT modeCount = (UINT)(sizeof(k_agx_scaled_modes_16_10) /
                                  sizeof(k_agx_scaled_modes_16_10[0]));
    for (UINT i = 0u; i < modeCount; ++i) {
        const UINT w = k_agx_scaled_modes_16_10[i].Width;
        const UINT h = k_agx_scaled_modes_16_10[i].Height;
        if (w <= nativeW && h <= nativeH && (w != nativeW || h != nativeH)) {
            status = AgxAddOneMonitorMode(
                adapter, pRecommendMonitorModes, w, h, nativeHz, hdrSupported, FALSE);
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
    if (adapter == NULL || pVidPnHWCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pVidPnHWCaps->SourceId >= AGX_KMDOD_MAX_VIEWS) {
        AgxDiagRecordFailure(adapter, AGX_DDI_QUERY_VIDPN_HW_CAPS,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (pVidPnHWCaps->TargetId >= AGX_KMDOD_MAX_CHILDREN ||
        !AgxIsChildConnected(adapter, pVidPnHWCaps->TargetId)) {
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

    /* Resolve bound target for VidPnSourceId; external outputs (dcpext0..2) stay
     * strictly isolated from Target 0 built-in panel presentation. */
    D3DDDI_VIDEO_PRESENT_TARGET_ID targetId =
        adapter->SourceToTarget[pPresentDisplayOnly->VidPnSourceId];
    if (targetId >= AGX_KMDOD_MAX_CHILDREN) {
        targetId = (pPresentDisplayOnly->VidPnSourceId < AGX_KMDOD_MAX_CHILDREN)
                       ? pPresentDisplayOnly->VidPnSourceId
                       : AGX_KMDOD_PANEL_CHILD_UID;
    }

    if (targetId != AGX_KMDOD_PANEL_CHILD_UID) {
        if (targetId >= AGX_KMDOD_MAX_CHILDREN ||
            !AgxIsChildConnected(adapter, targetId) ||
            !adapter->Children[targetId].Visible) {
            return STATUS_SUCCESS;
        }

        const AGX_KMDOD_CHILD_STATE *child = &adapter->Children[targetId];
        dcp_surface_desc_t dstSurf = child->Surface;
        if (dstSurf.base == NULL &&
            targetId == AGX_KMDOD_EXTDP0_CHILD_UID &&
            adapter->ExtDisplaySurface.base != NULL) {
            dstSurf = adapter->ExtDisplaySurface;
        }
        if (dstSurf.base == NULL || dstSurf.width == 0u || dstSurf.height == 0u) {
            return STATUS_SUCCESS;
        }

        const uint32_t extW =
            (child->VidPnActive && child->ActiveSrcWidth > 0u &&
             child->ActiveSrcWidth <= dstSurf.width)
                ? child->ActiveSrcWidth
                : dstSurf.width;
        const uint32_t extH =
            (child->VidPnActive && child->ActiveSrcHeight > 0u &&
             child->ActiveSrcHeight <= dstSurf.height)
                ? child->ActiveSrcHeight
                : dstSurf.height;

        if (pPresentDisplayOnly->pSource == NULL ||
            pPresentDisplayOnly->BytesPerPixel != 4u ||
            pPresentDisplayOnly->Pitch <= 0 ||
            ((ULONG)pPresentDisplayOnly->Pitch & 3u) != 0u ||
            (ULONGLONG)(ULONG)pPresentDisplayOnly->Pitch < (ULONGLONG)extW * 4ULL) {
            return STATUS_INVALID_PARAMETER;
        }

        dcp_surface_desc_t extSrc;
        extSrc.base         = pPresentDisplayOnly->pSource;
        extSrc.width        = extW;
        extSrc.height       = extH;
        extSrc.stride_bytes = (uint32_t)pPresentDisplayOnly->Pitch;
        extSrc.format       = DCP_FMT_B8G8R8X8;

        if (extW < dstSurf.width || extH < dstSurf.height) {
            const uint32_t offX = (dstSurf.width - extW) / 2u;
            const uint32_t offY = (dstSurf.height - extH) / 2u;
            dstSurf.base = (PUCHAR)dstSurf.base +
                           (SIZE_T)offY * (SIZE_T)dstSurf.stride_bytes +
                           (SIZE_T)offX * 4u;
            dstSurf.width  = extW;
            dstSurf.height = extH;
        }

        const BOOLEAN extHasDirty = (pPresentDisplayOnly->NumDirtyRects > 0u &&
                                     pPresentDisplayOnly->pDirtyRect != NULL)
                                        ? TRUE
                                        : FALSE;
        const BOOLEAN extHasMoves = (pPresentDisplayOnly->NumMoves > 0u &&
                                     pPresentDisplayOnly->pMoves != NULL)
                                        ? TRUE
                                        : FALSE;
        const ULONG extNumMoves = extHasMoves ? pPresentDisplayOnly->NumMoves : 0u;
        const ULONG extNumDirty = extHasDirty ? pPresentDisplayOnly->NumDirtyRects : 0u;

        if ((extNumMoves > 0u || extNumDirty > 0u) &&
            extNumMoves <= AGX_KMDOD_STACK_MOVES &&
            extNumDirty <= AGX_KMDOD_STACK_DIRTY) {
            dcp_move_rect_t moves[AGX_KMDOD_STACK_MOVES];
            dcp_rect_t      dirty[AGX_KMDOD_STACK_DIRTY];
            for (ULONG i = 0u; i < extNumMoves; ++i) {
                const D3DKMT_MOVE_RECT *wm = &pPresentDisplayOnly->pMoves[i];
                moves[i].src_x = (wm->SourcePoint.x > 0) ? (uint32_t)wm->SourcePoint.x : 0u;
                moves[i].src_y = (wm->SourcePoint.y > 0) ? (uint32_t)wm->SourcePoint.y : 0u;
                moves[i].dst   = AgxWinRectToDcp(&wm->DestRect);
            }
            for (ULONG i = 0u; i < extNumDirty; ++i) {
                dirty[i] = AgxWinRectToDcp(&pPresentDisplayOnly->pDirtyRect[i]);
            }
            return dcp_blit_present_moves_and_dirty(
                       &extSrc,
                       &dstSurf,
                       (extNumMoves > 0u) ? moves : NULL,
                       extNumMoves,
                       (extNumDirty > 0u) ? dirty : NULL,
                       extNumDirty,
                       &adapter->BlitStats)
                       ? STATUS_SUCCESS
                       : STATUS_INVALID_PARAMETER;
        }

        dcp_rect_t fullRect;
        fullRect.left   = 0u;
        fullRect.top    = 0u;
        fullRect.right  = extW;
        fullRect.bottom = extH;
        return dcp_blit_bgra8_to_10bit_rect(
                   &extSrc, &dstSurf, &fullRect, &adapter->BlitStats)
                   ? STATUS_SUCCESS
                   : STATUS_INVALID_PARAMETER;
    }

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
    if (tid >= AGX_KMDOD_MAX_CHILDREN || !AgxIsChildConnected(adapter, tid)) {
        return STATUS_INVALID_PARAMETER;
    }

    bool inVblank = true;
    uint32_t scanLine = 0u;
    if (!agx_wddm_get_target_scanline(&adapter->WddmCtrl, tid, AgxQueryNowNs(adapter),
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

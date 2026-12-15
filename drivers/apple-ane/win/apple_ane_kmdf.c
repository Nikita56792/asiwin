/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_kmdf.c - Apple Neural Engine (NPU) Windows 11 ARM64 KMDF 1.33 Driver
 *
 * Target Hardware:
 *   - ACPI\APN08112 (Apple M2 T8112, H14 16-core ANE, 15.8 TOPS — primary live ADT)
 *   - ACPI\APN08103 (M1 T8103 H13), ACPI\APN06020/06021 (M2 Pro/Max H14),
 *     ACPI\APN08132/06041 (M4 / M4 Max H16), ACPI\APPL000F (generic NPU)
 *   - ACPI\APPL8900 (legacy ACPI stub / Problem=28 elimination — strictly 0 MMIO
 *     reads/writes and 0 foreign IRQ hooks when ANE BARs are absent!)
 *
 * Responsibilities:
 *   1. KMDF 1.33 PnP / Power lifecycle with WDF S0 idle power management
 *      (D0 <-> D3 idle timeout -> 0 mW power draw during idle & Modern Standby).
 *   2. Strict physical-address BAR matching against live-ADT ANE/DART/PMGR windows
 *      (NEVER blindly maps unknown BARs such as COM0 UART0 0x235200000).
 *   3. Allocates 16 KiB-aligned 64-bit DMA common buffers (safe above 32 GiB / 1 TB)
 *      for 2-level DART-T8110/T8020 L1/L2 page tables and opaque tensor surfaces.
 *   4. Exposes `\\.\AppleAne` and `GUID_DEVINTERFACE_APPLE_ANE` and dispatches all
 *      8 frozen `"AANE"` IOCTLs (`GET_CAPS`, `ALLOC_SURFACE`, `FREE_SURFACE`,
 *      `SUBMIT_TASK`, `WAIT_FENCE`, `GET_STATS`, `WRITE_SURFACE`, `READ_SURFACE`)
 *      with zero raw user pointers.
 *
 * Phase-1 WDK Scaffold: compiles cleanly with Windows 11 WDK (ARM64 KMDF 1.33).
 * Zero FPU, zero banned CRT calls, zero bare static-assert keywords, zero raw userptrs.
 */

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "../include/apple_ane_ioctl.h"
#include "../core/apple_ane_soc.h"
#include "../core/apple_ane_hw.h"

#define APPLE_ANE_KMDF_L2_TABLES        4u     /* 4 * 32 MiB = 128 MiB IOVA coverage */
#define APPLE_ANE_MAX_SURFACE_BYTES     (64ULL * 1024ULL * 1024ULL)
#define APPLE_ANE_POOL_TAG              'enAA'

typedef struct _APPLE_ANE_MMIO_MAP {
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
    ULONG            Length;
    BOOLEAN          Mapped;
} APPLE_ANE_MMIO_MAP;

typedef struct _APPLE_ANE_SURFACE {
    BOOLEAN          InUse;
    uint32_t         Handle;
    uint32_t         UsageFlags;
    uint32_t         Dtype;
    uint32_t         DartSid;
    WDFFILEOBJECT    OwnerFile;
    uint64_t         LastSubmitFence;
    WDFCOMMONBUFFER  CommonBuffer;
    PVOID            CpuVa;
    PHYSICAL_ADDRESS PhysAddr;
    uint64_t         Iova;
    uint64_t         ActualSize;
} APPLE_ANE_SURFACE;

/* EL2 M4 H16 ANE hypercall constants (matching m1n1 hv_win_ane.h) */
#define APPLE_ANE_EL2_HVC_INFO            0xC600003BULL
#define APPLE_ANE_EL2_HVC_CTRL            0xC600003CULL
#define APPLE_ANE_EL2_INFO_MAGIC          0x414E4531u /* "ANE1" */
#define APPLE_ANE_EL2_INFO_SIZE           216u
#define APPLE_ANE_EL2_CTRL_OP_POWER_ON    1ULL
#define APPLE_ANE_EL2_CTRL_OP_POWER_OFF   2ULL

typedef struct _APPLE_ANE_DEVICE_CTX {
    WDFDEVICE                      Device;
    WDFDMAENABLER                  DmaEnabler;
    WDFWAITLOCK                    IoLock;
    WDFSPINLOCK                    Lock;
    WDFINTERRUPT                   Interrupt;
    KEVENT                         FenceEvent;
    BOOLEAN                        El2InfoQueried;
    BOOLEAN                        El2PoweredOn;

    const apple_ane_soc_profile_t *Soc;
    APPLE_ANE_MMIO_MAP             Banks[APPLE_ANE_BANK_COUNT];
    uint32_t                       BarsMappedMask;
    ULONG                          El2AneGatePolicy; /* 0=off, 1=force on, 2=auto on HW_READY */
    BOOLEAN                        IsStubHid;
    BOOLEAN                        El2HwReady;
    BOOLEAN                        El2AneGateEnabled;
    BOOLEAN                        AllowPmgrPowerOn;

    /* 16 KiB-aligned 2/3-level DART-T8110/T8020 page table common buffers */
    WDFCOMMONBUFFER                DartL0Buf;
    WDFCOMMONBUFFER                DartL1Buf;
    WDFCOMMONBUFFER                DartL2Bufs[APPLE_ANE_KMDF_L2_TABLES];
    apple_ane_dart_pt_pool_t       PtPool;
    BOOLEAN                        PtPoolAllocated;

    /* Freestanding C11 core ANE + DART-T8110 engine */
    apple_ane_hw_t                 Hw;

    /* Opaque surface table (zero raw user pointers) */
    uint32_t                       NextSurfaceHandle;
    uint32_t                       ActiveSurfaces;
    APPLE_ANE_SURFACE              Surfaces[APPLE_ANE_MAX_SURFACES];
} APPLE_ANE_DEVICE_CTX, *PAPPLE_ANE_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_ANE_DEVICE_CTX, AppleAneGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleAneEvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleAneEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleAneEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleAneEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleAneEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR AppleAneEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleAneEvtInterruptDpc;
EVT_WDF_FILE_CLEANUP AppleAneEvtFileCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleAneEvtIoDeviceControl;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, AppleAneEvtDriverDeviceAdd)
#pragma alloc_text(PAGE, AppleAneEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, AppleAneEvtDeviceReleaseHardware)
#endif

/* ==========================================================================
 * Helpers: Status Mapping, Safe MMIO Callbacks, ACPI HID & Registry Probing
 * ========================================================================== */

static NTSTATUS AppleAneStatusToNt(apple_ane_status_t st)
{
    switch (st) {
    case APPLE_ANE_OK:                   return STATUS_SUCCESS;
    case APPLE_ANE_ERR_INVALID_ARG:      return STATUS_INVALID_PARAMETER;
    case APPLE_ANE_ERR_BAD_MAGIC:        return STATUS_INVALID_PARAMETER;
    case APPLE_ANE_ERR_BAD_VERSION:      return STATUS_REVISION_MISMATCH;
    case APPLE_ANE_ERR_BUFFER_TOO_SMALL: return STATUS_BUFFER_TOO_SMALL;
    case APPLE_ANE_ERR_UNSUPPORTED:      return STATUS_NOT_SUPPORTED;
    case APPLE_ANE_ERR_INVALID_HANDLE:   return STATUS_INVALID_HANDLE;
    case APPLE_ANE_ERR_NO_MEMORY:        return STATUS_INSUFFICIENT_RESOURCES;
    case APPLE_ANE_ERR_OUT_OF_RANGE:     return STATUS_INVALID_PARAMETER;
    case APPLE_ANE_ERR_MISALIGNED:       return STATUS_DATATYPE_MISALIGNMENT;
    case APPLE_ANE_ERR_BUSY:             return STATUS_DEVICE_BUSY;
    case APPLE_ANE_ERR_TIMEOUT:          return STATUS_IO_TIMEOUT;
    case APPLE_ANE_ERR_STATE:            return STATUS_INVALID_DEVICE_STATE;
    case APPLE_ANE_ERR_HW_FAULT:         return STATUS_DEVICE_HARDWARE_ERROR;
    case APPLE_ANE_ERR_HW_GATED:         return STATUS_DEVICE_NOT_READY;
    case APPLE_ANE_ERR_NO_HW:            return STATUS_DEVICE_DOES_NOT_EXIST;
    case APPLE_ANE_ERR_DART_FAULT:       return STATUS_ACCESS_VIOLATION;
    default:                             return STATUS_UNSUCCESSFUL;
    }
}

static uint64_t AppleAneNowMs(VOID)
{
    ULONGLONG ticks = KeQueryInterruptTime();
    return (uint64_t)(ticks / 10000ULL);
}

static uint32_t AppleAneMmioRead32(void *ctx, uint32_t bank, uint32_t offset)
{
    PAPPLE_ANE_DEVICE_CTX dev = (PAPPLE_ANE_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_ANE_BANK_COUNT ||
        !dev->Banks[bank].Mapped || (offset + sizeof(ULONG)) > dev->Banks[bank].Length) {
        return 0xFFFFFFFFu;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)dev->Banks[bank].Va + offset));
}

static void AppleAneMmioWrite32(void *ctx, uint32_t bank, uint32_t offset, uint32_t val)
{
    PAPPLE_ANE_DEVICE_CTX dev = (PAPPLE_ANE_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_ANE_BANK_COUNT ||
        !dev->Banks[bank].Mapped || (offset + sizeof(ULONG)) > dev->Banks[bank].Length) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)dev->Banks[bank].Va + offset), val);
}

static uint64_t AppleAneMmioRead64(void *ctx, uint32_t bank, uint32_t offset)
{
    uint32_t lo = AppleAneMmioRead32(ctx, bank, offset);
    uint32_t hi = AppleAneMmioRead32(ctx, bank, offset + 4u);
    return (uint64_t)lo | ((uint64_t)hi << 32u);
}

static void AppleAneMmioWrite64(void *ctx, uint32_t bank, uint32_t offset, uint64_t val)
{
    AppleAneMmioWrite32(ctx, bank, offset, (uint32_t)(val & 0xFFFFFFFFULL));
    AppleAneMmioWrite32(ctx, bank, offset + 4u, (uint32_t)(val >> 32u));
}

static void AppleAneUdelay(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor((us > 50u) ? 50u : us);
}

static APPLE_ANE_SURFACE *AppleAneFindSurface(PAPPLE_ANE_DEVICE_CTX dev, uint32_t handle)
{
    if (handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (dev->Surfaces[i].InUse && dev->Surfaces[i].Handle == handle) {
            return &dev->Surfaces[i];
        }
    }
    return NULL;
}

static const apple_ane_soc_profile_t *AppleAneDetectSocFromHardwareId(_In_ WDFDEVICE Device,
                                                                      _Out_ PBOOLEAN IsStubHid)
{
    WDFMEMORY mem = NULL;
    NTSTATUS status;
    const apple_ane_soc_profile_t *soc = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);

    *IsStubHid = FALSE;

    status = WdfDeviceAllocAndQueryProperty(Device,
                                            DevicePropertyHardwareID,
                                            PagedPool,
                                            WDF_NO_OBJECT_ATTRIBUTES,
                                            &mem);
    if (NT_SUCCESS(status) && mem != NULL) {
        size_t bytes = 0u;
        const WCHAR *wbuf = (const WCHAR *)WdfMemoryGetBuffer(mem, &bytes);
        size_t wchars = bytes / sizeof(WCHAR);
        char asciiBuf[96];
        size_t out = 0u;

        for (size_t i = 0u; i < wchars && out + 1u < sizeof(asciiBuf); ++i) {
            WCHAR ch = wbuf[i];
            if (ch == L'\0') {
                asciiBuf[out++] = ' ';
            } else if (ch >= 0x20u && ch < 0x7Fu) {
                asciiBuf[out++] = (char)ch;
            }
        }
        asciiBuf[out] = '\0';

        {
            const apple_ane_soc_profile_t *matched = apple_ane_soc_find_by_hid(asciiBuf);
            BOOLEAN hasSpecificAneHid = FALSE;
            if (matched != NULL) {
                soc = matched;
            }
            /* Legacy ACPI\APPL8900 without any APN0* hardware ID stays fail-closed stub */
            for (size_t k = 0u; (k + 4u) <= out; ++k) {
                if ((asciiBuf[k] == 'A' || asciiBuf[k] == 'a') &&
                    (asciiBuf[k + 1u] == 'P' || asciiBuf[k + 1u] == 'p') &&
                    (asciiBuf[k + 2u] == 'N' || asciiBuf[k + 2u] == 'n') &&
                    asciiBuf[k + 3u] == '0') {
                    hasSpecificAneHid = TRUE;
                    break;
                }
            }
            if (!hasSpecificAneHid) {
                for (size_t k = 0u; (k + 8u) <= out; ++k) {
                    if ((asciiBuf[k] == 'A' || asciiBuf[k] == 'a') &&
                        (asciiBuf[k + 1u] == 'P' || asciiBuf[k + 1u] == 'p') &&
                        (asciiBuf[k + 2u] == 'P' || asciiBuf[k + 2u] == 'p') &&
                        (asciiBuf[k + 3u] == 'L' || asciiBuf[k + 3u] == 'l') &&
                        asciiBuf[k + 4u] == '8' && asciiBuf[k + 5u] == '9' &&
                        asciiBuf[k + 6u] == '0' && asciiBuf[k + 7u] == '0') {
                        *IsStubHid = TRUE;
                        break;
                    }
                }
            }
        }
        WdfObjectDelete(mem);
    }
    return soc;
}

static VOID AppleAneReadRegistryGates(_In_ WDFDEVICE Device, PAPPLE_ANE_DEVICE_CTX dev)
{
    WDFKEY key = NULL;
    NTSTATUS status;
    ULONG val = 0u;
    DECLARE_CONST_UNICODE_STRING(el2Name, L"El2AneGateEnabled");
    DECLARE_CONST_UNICODE_STRING(pmgrName, L"AllowPmgrPowerOn");

    dev->El2AneGatePolicy  = dev->IsStubHid ? 0u : 2u;
    dev->El2AneGateEnabled = FALSE;
    dev->AllowPmgrPowerOn  = dev->IsStubHid ? FALSE : TRUE;

    status = WdfDeviceOpenRegistryKey(Device,
                                      PLUGPLAY_REGKEY_DEVICE,
                                      KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status) || key == NULL) {
        return;
    }

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &el2Name, &val))) {
        dev->El2AneGatePolicy = val;
    }
    val = 0u;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &pmgrName, &val))) {
        dev->AllowPmgrPowerOn = (val != 0u) ? TRUE : FALSE;
    }

    WdfRegistryClose(key);
}

static NTSTATUS AppleAneMapMmioBank(PAPPLE_ANE_DEVICE_CTX dev,
                                    uint32_t bank,
                                    PHYSICAL_ADDRESS pa,
                                    ULONG len)
{
    PVOID va;
    if (bank >= APPLE_ANE_BANK_COUNT || len == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (dev->Banks[bank].Mapped) {
        return STATUS_SUCCESS;
    }
    va = MmMapIoSpaceEx(pa, len, PAGE_READWRITE | PAGE_NOCACHE);
    if (va == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    dev->Banks[bank].Va     = va;
    dev->Banks[bank].Pa     = pa;
    dev->Banks[bank].Length = len;
    dev->Banks[bank].Mapped = TRUE;
    dev->BarsMappedMask    |= APPLE_ANE_BANK_BIT(bank);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAneAllocDartPtPool(PAPPLE_ANE_DEVICE_CTX dev)
{
    NTSTATUS status;
    const SIZE_T tableBytes = (SIZE_T)AANE_DART_ENTRIES_PER_TABLE * sizeof(uint64_t);

    if (dev->PtPoolAllocated) {
        return STATUS_SUCCESS;
    }

    RtlZeroMemory(&dev->PtPool, sizeof(dev->PtPool));

    if (dev->Soc != NULL &&
        dev->Soc->dart.version == APPLE_ANE_DART_T8110 &&
        dev->Soc->dart.vm_base >= AANE_DART_L1_SPAN_BYTES) {
        status = WdfCommonBufferCreate(dev->DmaEnabler, tableBytes,
                                       WDF_NO_OBJECT_ATTRIBUTES, &dev->DartL0Buf);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        dev->PtPool.l0_va = (uint64_t *)WdfCommonBufferGetAlignedVirtualAddress(dev->DartL0Buf);
        dev->PtPool.l0_pa = (uint64_t)WdfCommonBufferGetAlignedLogicalAddress(dev->DartL0Buf).QuadPart;
        RtlZeroMemory(dev->PtPool.l0_va, tableBytes);
    }

    status = WdfCommonBufferCreate(dev->DmaEnabler, tableBytes,
                                   WDF_NO_OBJECT_ATTRIBUTES, &dev->DartL1Buf);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    dev->PtPool.l1_va = (uint64_t *)WdfCommonBufferGetAlignedVirtualAddress(dev->DartL1Buf);
    dev->PtPool.l1_pa = (uint64_t)WdfCommonBufferGetAlignedLogicalAddress(dev->DartL1Buf).QuadPart;
    RtlZeroMemory(dev->PtPool.l1_va, tableBytes);

    for (uint32_t i = 0u; i < APPLE_ANE_KMDF_L2_TABLES; ++i) {
        status = WdfCommonBufferCreate(dev->DmaEnabler, tableBytes,
                                       WDF_NO_OBJECT_ATTRIBUTES, &dev->DartL2Bufs[i]);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        dev->PtPool.l2_va[i] = (uint64_t *)WdfCommonBufferGetAlignedVirtualAddress(dev->DartL2Bufs[i]);
        dev->PtPool.l2_pa[i] = (uint64_t)WdfCommonBufferGetAlignedLogicalAddress(dev->DartL2Bufs[i]).QuadPart;
        RtlZeroMemory(dev->PtPool.l2_va[i], tableBytes);
    }
    dev->PtPool.l2_count = APPLE_ANE_KMDF_L2_TABLES;
    dev->PtPoolAllocated = TRUE;
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * DriverEntry & KMDF PnP / Power Callbacks
 * ========================================================================== */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AppleAneEvtDriverDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS AppleAneEvtDriverDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idleSettings;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE device;
    PAPPLE_ANE_DEVICE_CTX dev;
    DECLARE_CONST_UNICODE_STRING(dosName, APPLE_ANE_DOS_DEVICE_NAME);

    PAGED_CODE();
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleAneEvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleAneEvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleAneEvtDeviceD0Entry;
    pnp.EvtDeviceD0Exit          = AppleAneEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    {
        WDF_FILEOBJECT_CONFIG fileCfg;
        WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK,
                                   AppleAneEvtFileCleanup);
        WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, WDF_NO_OBJECT_ATTRIBUTES);
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_ANE_DEVICE_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    dev = AppleAneGetContext(device);
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Device            = device;
    dev->NextSurfaceHandle = 1u;
    dev->Soc               = apple_ane_soc_find_by_id(APPLE_ANE_SOC_T8112);
    KeInitializeEvent(&dev->FenceEvent, NotificationEvent, FALSE);

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->IoLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 64-bit Scatter/Gather DMA Enabler (16 KiB aligned, safe above 32 GiB / 1 TB) */
    {
        WDF_DMA_ENABLER_CONFIG dmaCfg;
        WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfileScatterGather64Duplex,
                                    (size_t)APPLE_ANE_MAX_SURFACE_BYTES);
        WdfDeviceSetAlignmentRequirement(device, APPLE_ANE_PAGE_SIZE - 1u);
        status = WdfDmaEnablerCreate(device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &dev->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    /* Configure WDF S0 idle policy so ANE enters 0 mW D3 when idle & stays off in S0ix */
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idleSettings, IdleCannotWakeFromS0);
    idleSettings.IdleTimeout                 = APPLE_ANE_IDLE_D3_TIMEOUT_MS;
    idleSettings.UserControlOfIdleSettings   = IdleAllowUserControl;
    idleSettings.Enabled                     = WdfTrue;
    idleSettings.PowerUpIdleDeviceOnSystemWake = WdfFalse;
    (void)WdfDeviceAssignS0IdleSettings(device, &idleSettings);

    /* Detect SoC & stub HID up-front so legacy ACPI\APPL8900 never steals \\.\AppleAne
     * from a real platform ANE node (e.g. ACPI\APN08132 on M4 or ACPI\APN08112 on M2). */
    dev->Soc = AppleAneDetectSocFromHardwareId(device, &dev->IsStubHid);

    /* Create \\.\AppleAne symlink for real ANE nodes only (stub APPL8900 still exposes
     * GUID_DEVINTERFACE_APPLE_ANE and returns Problem=0 without shadowing real NPU!). */
    if (!dev->IsStubHid) {
        status = WdfDeviceCreateSymbolicLink(device, &dosName);
        if (!NT_SUCCESS(status) && status != STATUS_OBJECT_NAME_COLLISION) {
            return status;
        }
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_ANE, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    {
        WDF_OBJECT_ATTRIBUTES qAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
        qAttrs.ExecutionLevel = WdfExecutionLevelPassive;
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
        qcfg.EvtIoDeviceControl = AppleAneEvtIoDeviceControl;
        status = WdfIoQueueCreate(device, &qcfg, &qAttrs, WDF_NO_HANDLE);
    }
    return status;
}

static BOOLEAN AppleAneEl2QueryInfo(VOID)
{
    PVOID pageBuf;
    PHYSICAL_ADDRESS phys;
    BOOLEAN ok = FALSE;

    pageBuf = ExAllocatePool2(POOL_FLAG_NON_PAGED, PAGE_SIZE, APPLE_ANE_POOL_TAG);
    if (pageBuf == NULL) {
        return FALSE;
    }
    RtlZeroMemory(pageBuf, PAGE_SIZE);
    phys = MmGetPhysicalAddress(pageBuf);
    KeMemoryBarrier();
#if defined(_MSC_VER) && defined(_M_ARM64)
    (VOID)__hvc(0u, APPLE_ANE_EL2_HVC_INFO, (ULONG64)phys.QuadPart, (ULONG64)APPLE_ANE_EL2_INFO_SIZE);
#else
    UNREFERENCED_PARAMETER(phys);
#endif
    KeMemoryBarrier();
    if (*((const uint32_t *)pageBuf) == APPLE_ANE_EL2_INFO_MAGIC) {
        ok = TRUE;
    }
    ExFreePoolWithTag(pageBuf, APPLE_ANE_POOL_TAG);
    return ok;
}

static VOID AppleAneEl2Ctrl(uint64_t op)
{
    KeMemoryBarrier();
#if defined(_MSC_VER) && defined(_M_ARM64)
    (VOID)__hvc(0u, APPLE_ANE_EL2_HVC_CTRL, (ULONG64)op, 0ULL);
#else
    UNREFERENCED_PARAMETER(op);
#endif
    KeMemoryBarrier();
}

VOID AppleAneEvtFileCleanup(_In_ WDFFILEOBJECT FileObject)
{
    WDFDEVICE device = WdfFileObjectGetDevice(FileObject);
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(device);
    WDFCOMMONBUFFER toDelete[APPLE_ANE_MAX_SURFACES];
    uint32_t delCount = 0u;

    WdfWaitLockAcquire(dev->IoLock, NULL);
    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (dev->Surfaces[i].InUse && dev->Surfaces[i].OwnerFile == FileObject) {
            if (dev->Hw.dart.initialized && dev->Surfaces[i].Iova != 0ULL) {
                (void)apple_ane_dart_unmap(&dev->Hw.dart, dev->Surfaces[i].Iova);
            }
            if (dev->Surfaces[i].CommonBuffer != NULL && delCount < APPLE_ANE_MAX_SURFACES) {
                toDelete[delCount++] = dev->Surfaces[i].CommonBuffer;
            }
            RtlZeroMemory(&dev->Surfaces[i], sizeof(dev->Surfaces[i]));
            if (dev->ActiveSurfaces > 0u) {
                dev->ActiveSurfaces--;
            }
        }
    }
    WdfWaitLockRelease(dev->IoLock);

    for (uint32_t i = 0u; i < delCount; ++i) {
        WdfObjectDelete(toDelete[i]);
    }
}

NTSTATUS AppleAneEvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                                          _In_ WDFCMRESLIST ResourcesRaw,
                                          _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(Device);
    ULONG count;
    BOOLEAN hasIrq = FALSE;
    ULONG irqIdx = 0u;
    apple_ane_mmio_ops_t ops;
    apple_ane_hw_config_t hwCfg;
    apple_ane_status_t ast;
    NTSTATUS status;

    PAGED_CODE();

    dev->Soc = AppleAneDetectSocFromHardwareId(Device, &dev->IsStubHid);
    AppleAneReadRegistryGates(Device, dev);
    dev->BarsMappedMask = 0u;
    dev->El2HwReady     = FALSE;

    /*
     * STRICT PHYSICAL BAR MATCHING:
     * Only map memory descriptors that match verified ANE/DART-ANE/PMGR physical
     * bases for the active SoC. Legacy ACPI\APPL8900 stub nodes skip BAR/IRQ
     * mapping completely -> 0 MMIO reads, 0 foreign IRQs, Problem=0!
     */
    if (!dev->IsStubHid) {
        count = WdfCmResourceListGetCount(ResourcesTranslated);
        for (ULONG i = 0u; i < count; ++i) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
            if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) {
                uint64_t pa = (uint64_t)desc->u.Memory.Start.QuadPart;
                uint32_t len = (uint32_t)desc->u.Memory.Length;
                uint32_t bank = 0u;
                if (desc->Type == CmResourceTypeMemoryLarge) {
                    ULONGLONG largeLen = RtlCmDecodeMemIoResource(desc, NULL);
                    if (largeLen == 0ULL || largeLen > 0x08000000ULL) {
                        continue;
                    }
                    len = (uint32_t)largeLen;
                }
                if (apple_ane_soc_match_bar(dev->Soc, pa, len, &bank)) {
                    status = AppleAneMapMmioBank(dev, bank, desc->u.Memory.Start, len);
                    if (!NT_SUCCESS(status)) {
                        return status;
                    }
                }
            } else if (desc->Type == CmResourceTypeInterrupt && !hasIrq) {
                hasIrq = TRUE;
                irqIdx = i;
            }
        }
    }

    /* Connect ANE interrupt ONLY when real ANE engine + DART-LLT BARs were matched */
    if (hasIrq && dev->Interrupt == NULL &&
        (dev->BarsMappedMask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE)) != 0u &&
        (dev->BarsMappedMask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT)) != 0u) {
        WDF_INTERRUPT_CONFIG icfg;
        WDF_INTERRUPT_CONFIG_INIT(&icfg, AppleAneEvtInterruptIsr, AppleAneEvtInterruptDpc);
        icfg.InterruptRaw        = WdfCmResourceListGetDescriptor(ResourcesRaw, irqIdx);
        icfg.InterruptTranslated = WdfCmResourceListGetDescriptor(ResourcesTranslated, irqIdx);
        status = WdfInterruptCreate(Device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &dev->Interrupt);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    ops.ctx     = dev;
    ops.read32  = AppleAneMmioRead32;
    ops.write32 = AppleAneMmioWrite32;
    ops.read64  = AppleAneMmioRead64;
    ops.write64 = AppleAneMmioWrite64;
    ops.udelay  = AppleAneUdelay;

    /*
     * Evaluate ACPI ANE0 / EL2 HW_READY status:
     *   - Must NOT be legacy APPL8900 stub.
     *   - Must have matched ANE Engine + DART-LLT BARs.
     *   - Must have either PMGR1 BAR mapped OR EL2-prepowered ANE0 resources
     *     (DAPF_LLT or PMGR_PERF BAR + remapped interrupt).
     */
    {
        const uint32_t coreBars = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_ENGINE) |
                                  APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DART_LLT);
        const uint32_t el2PrepBars = APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_DAPF_LLT) |
                                     APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR_PERF);
        BOOLEAN hasCoreBars = ((dev->BarsMappedMask & coreBars) == coreBars) ? TRUE : FALSE;
        BOOLEAN hasPmgrOrEl2 = ((dev->BarsMappedMask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) != 0u) ||
                               (((dev->BarsMappedMask & el2PrepBars) != 0u) && hasIrq);
        dev->El2HwReady = (!dev->IsStubHid && hasCoreBars && hasPmgrOrEl2) ? TRUE : FALSE;
    }

    if (dev->El2HwReady && dev->Soc->ane_gen == APPLE_ANE_GEN_H16 &&
        (dev->BarsMappedMask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) == 0u) {
        dev->El2InfoQueried = AppleAneEl2QueryInfo();
        if (!dev->El2InfoQueried) {
            /* Fail closed if EL2 did not expose ANE1 handoff on lazy-powered M4 */
            dev->El2HwReady = FALSE;
        }
    }

    if (dev->El2AneGatePolicy == 0u) {
        dev->El2AneGateEnabled = FALSE;
    } else if (dev->El2AneGatePolicy == 1u) {
        dev->El2AneGateEnabled = TRUE;
    } else {
        dev->El2AneGateEnabled = dev->El2HwReady;
    }

    RtlZeroMemory(&hwCfg, sizeof(hwCfg));
    hwCfg.bars_mapped_mask = dev->BarsMappedMask;
    hwCfg.el2_ane_enabled  = dev->El2AneGateEnabled ? true : false;
    hwCfg.allow_pmgr_power = dev->AllowPmgrPowerOn ? true : false;
    hwCfg.watchdog_ms      = APPLE_ANE_WATCHDOG_TIMEOUT_MS;
    hwCfg.idle_d3_ms       = APPLE_ANE_IDLE_D3_TIMEOUT_MS;
    hwCfg.el2_hw_ready     = dev->El2HwReady ? true : false;

    ast = apple_ane_hw_init(&dev->Hw, dev->Soc, &ops, &hwCfg);
    if (ast != APPLE_ANE_OK) {
        return AppleAneStatusToNt(ast);
    }

    /* Allocate 2-level 16 KiB DART page tables only when real ANE BARs exist */
    if (dev->Hw.state == APPLE_ANE_STATE_BARS_MAPPED) {
        status = AppleAneAllocDartPtPool(dev);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS AppleAneEvtDeviceReleaseHardware(_In_ WDFDEVICE Device,
                                          _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(Device);
    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    (void)apple_ane_hw_shutdown(&dev->Hw);

    for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
        if (dev->Surfaces[i].InUse && dev->Surfaces[i].CommonBuffer != NULL) {
            WdfObjectDelete(dev->Surfaces[i].CommonBuffer);
            dev->Surfaces[i].CommonBuffer = NULL;
            dev->Surfaces[i].InUse = FALSE;
        }
    }
    dev->ActiveSurfaces = 0u;

    for (uint32_t i = 0u; i < APPLE_ANE_KMDF_L2_TABLES; ++i) {
        if (dev->DartL2Bufs[i] != NULL) {
            WdfObjectDelete(dev->DartL2Bufs[i]);
            dev->DartL2Bufs[i] = NULL;
        }
    }
    if (dev->DartL1Buf != NULL) {
        WdfObjectDelete(dev->DartL1Buf);
        dev->DartL1Buf = NULL;
    }
    if (dev->DartL0Buf != NULL) {
        WdfObjectDelete(dev->DartL0Buf);
        dev->DartL0Buf = NULL;
    }
    dev->PtPoolAllocated = FALSE;

    for (uint32_t b = 0u; b < APPLE_ANE_BANK_COUNT; ++b) {
        if (dev->Banks[b].Mapped && dev->Banks[b].Va != NULL) {
            MmUnmapIoSpace(dev->Banks[b].Va, dev->Banks[b].Length);
            dev->Banks[b].Va     = NULL;
            dev->Banks[b].Mapped = FALSE;
        }
    }
    dev->BarsMappedMask = 0u;
    return STATUS_SUCCESS;
}

NTSTATUS AppleAneEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PrevState)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(Device);
    uint64_t now_ms = AppleAneNowMs();
    UNREFERENCED_PARAMETER(PrevState);

    WdfWaitLockAcquire(dev->IoLock, NULL);
    /* On M4 H16 under lazy EL2 PMGR, power on all 5 ANE domains + DAPF via EL2 HVC
     * BEFORE touching DART-ANE or ANE+0x0000 (prevents Synchronous External Abort!). */
    if (dev->Soc->ane_gen == APPLE_ANE_GEN_H16 && dev->El2HwReady && dev->El2InfoQueried &&
        (dev->BarsMappedMask & APPLE_ANE_BANK_BIT(APPLE_ANE_BANK_PMGR)) == 0u &&
        !dev->El2PoweredOn) {
        AppleAneEl2Ctrl(APPLE_ANE_EL2_CTRL_OP_POWER_ON);
        dev->El2PoweredOn = TRUE;
    }

    if (dev->Hw.state == APPLE_ANE_STATE_IDLE_D3) {
        (void)apple_ane_hw_exit_idle_d0(&dev->Hw, now_ms);
    } else if (dev->Hw.state == APPLE_ANE_STATE_BARS_MAPPED ||
               dev->Hw.state == APPLE_ANE_STATE_HW_GATED) {
        const apple_ane_dart_pt_pool_t *pool = dev->PtPoolAllocated ? &dev->PtPool : NULL;
        (void)apple_ane_hw_bringup(&dev->Hw, pool, now_ms);
    }
    WdfWaitLockRelease(dev->IoLock);

    /*
     * Always return STATUS_SUCCESS even in STUB_ACPI or HW_GATED states so
     * Device Manager shows Problem=0 and `\\.\AppleAne` reports honest state!
     */
    return STATUS_SUCCESS;
}

NTSTATUS AppleAneEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(Device);
    UNREFERENCED_PARAMETER(TargetState);

    WdfWaitLockAcquire(dev->IoLock, NULL);
    if (dev->Hw.state == APPLE_ANE_STATE_RUNNING ||
        dev->Hw.state == APPLE_ANE_STATE_TQ_READY ||
        dev->Hw.state == APPLE_ANE_STATE_DART_READY) {
        /* Enter 0 mW D3 idle / Modern Standby power-gated state */
        (void)apple_ane_hw_enter_idle_d3(&dev->Hw);
    }
    if (dev->El2PoweredOn) {
        AppleAneEl2Ctrl(APPLE_ANE_EL2_CTRL_OP_POWER_OFF);
        dev->El2PoweredOn = FALSE;
    }
    WdfWaitLockRelease(dev->IoLock);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Interrupt Service Routine & Deferred Procedure Call
 * ========================================================================== */

BOOLEAN AppleAneEvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageID);

    if (!apple_ane_hw_ack_and_mask_irq(&dev->Hw)) {
        return FALSE;
    }
    KeMemoryBarrier();
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AppleAneEvtInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(AssociatedObject);
    uint32_t completed = 0u;

    WdfSpinLockAcquire(dev->Lock);
    WdfInterruptAcquireLock(Interrupt);
    (void)apple_ane_hw_handle_irq(&dev->Hw, AppleAneNowMs(), &completed);
    WdfInterruptReleaseLock(Interrupt);
    WdfSpinLockRelease(dev->Lock);

    if (completed > 0u) {
        KeSetEvent(&dev->FenceEvent, IO_NO_INCREMENT, FALSE);
    }
}

/* ==========================================================================
 * Frozen KM <-> UM IOCTL Dispatcher (`IOCTL_APPLE_ANE_*`, "AANE" v1)
 * ========================================================================== */

VOID AppleAneEvtIoDeviceControl(_In_ WDFQUEUE Queue,
                                _In_ WDFREQUEST Request,
                                _In_ size_t OutputBufferLength,
                                _In_ size_t InputBufferLength,
                                _In_ ULONG IoControlCode)
{
    PAPPLE_ANE_DEVICE_CTX dev = AppleAneGetContext(WdfIoQueueGetDevice(Queue));
    PVOID inBuf = NULL;
    PVOID outBuf = NULL;
    size_t inLen = 0u;
    size_t outLen = 0u;
    size_t bytesReturned = 0u;
    NTSTATUS status;
    apple_ane_status_t ast = APPLE_ANE_OK;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    /* METHOD_BUFFERED shares one kernel-probed SystemBuffer for input and output */
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(apple_ane_ioctl_hdr_t), &inBuf, &inLen);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(apple_ane_ioctl_hdr_t), &outBuf, &outLen);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_ANE_GET_CAPS: {
        apple_ane_get_caps_t *req = (apple_ane_get_caps_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            WdfSpinLockAcquire(dev->Lock);
            apple_ane_hw_fill_caps(&dev->Hw, req);
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_ALLOC_SURFACE: {
        apple_ane_alloc_surface_t *req = (apple_ane_alloc_surface_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            uint64_t aligned_sz = 0ULL;
            if (req->size_bytes == 0ULL || req->size_bytes > APPLE_ANE_MAX_SURFACE_BYTES) {
                ast = APPLE_ANE_ERR_OUT_OF_RANGE;
            } else {
                aligned_sz = (req->size_bytes + AANE_DART_PAGE_MASK) & ~AANE_DART_PAGE_MASK;
            }
            if (ast != APPLE_ANE_OK || aligned_sz == 0ULL ||
                aligned_sz > APPLE_ANE_MAX_SURFACE_BYTES ||
                (req->usage_flags & ~APPLE_ANE_SURF_FLAGS_MASK) != 0u ||
                req->dtype > APPLE_ANE_DTYPE_BF16) {
                ast = APPLE_ANE_ERR_OUT_OF_RANGE;
            } else if (dev->Hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                       dev->Hw.state == APPLE_ANE_STATE_HW_GATED) {
                ast = APPLE_ANE_ERR_HW_GATED;
            } else if (!dev->Hw.dart.initialized) {
                ast = APPLE_ANE_ERR_STATE;
            } else {
                WDFCOMMONBUFFER cb = NULL;
                status = WdfCommonBufferCreate(dev->DmaEnabler, (SIZE_T)aligned_sz,
                                               WDF_NO_OBJECT_ATTRIBUTES, &cb);
                if (!NT_SUCCESS(status)) {
                    ast = APPLE_ANE_ERR_NO_MEMORY;
                } else {
                    PHYSICAL_ADDRESS pa = WdfCommonBufferGetAlignedLogicalAddress(cb);
                    uint32_t prot = ((req->usage_flags & (APPLE_ANE_SURF_OUTPUT_TENSOR |
                                                          APPLE_ANE_SURF_INTERMEDIATE)) != 0u)
                                        ? AANE_DART_PROT_RW
                                        : AANE_DART_PROT_READ;
                    uint32_t sid = dev->Soc->dart.active_sids[0];
                    uint64_t iova = 0ULL;
                    WDFFILEOBJECT reqFile = WdfRequestGetFileObject(Request);

                    WdfWaitLockAcquire(dev->IoLock, NULL);
                    if (dev->Hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                        dev->Hw.state == APPLE_ANE_STATE_HW_GATED) {
                        ast = APPLE_ANE_ERR_HW_GATED;
                    } else if (!dev->Hw.dart.initialized) {
                        ast = APPLE_ANE_ERR_STATE;
                    } else {
                        ast = apple_ane_dart_map(&dev->Hw.dart, sid, (uint64_t)pa.QuadPart,
                                                 aligned_sz, prot, &iova);
                    }
                    if (ast == APPLE_ANE_OK) {
                        ast = APPLE_ANE_ERR_NO_MEMORY;
                        for (uint32_t i = 0u; i < APPLE_ANE_MAX_SURFACES; ++i) {
                            if (!dev->Surfaces[i].InUse) {
                                uint32_t handle = dev->NextSurfaceHandle++;
                                if (handle == 0u) {
                                    handle = dev->NextSurfaceHandle++;
                                }
                                dev->Surfaces[i].InUse           = TRUE;
                                dev->Surfaces[i].Handle          = handle;
                                dev->Surfaces[i].OwnerFile       = reqFile;
                                dev->Surfaces[i].LastSubmitFence = 0ULL;
                                dev->Surfaces[i].UsageFlags      = req->usage_flags;
                                dev->Surfaces[i].Dtype           = req->dtype;
                                dev->Surfaces[i].DartSid         = sid;
                                dev->Surfaces[i].CommonBuffer    = cb;
                                dev->Surfaces[i].CpuVa           = WdfCommonBufferGetAlignedVirtualAddress(cb);
                                dev->Surfaces[i].PhysAddr        = pa;
                                dev->Surfaces[i].Iova            = iova;
                                dev->Surfaces[i].ActualSize      = aligned_sz;
                                dev->ActiveSurfaces++;

                                req->surface_handle = dev->Surfaces[i].Handle;
                                req->dart_sid       = sid;
                                req->actual_size    = aligned_sz;
                                req->device_iova    = iova;
                                ast = APPLE_ANE_OK;
                                break;
                            }
                        }
                        if (ast != APPLE_ANE_OK) {
                            (void)apple_ane_dart_unmap(&dev->Hw.dart, iova);
                        }
                    }
                    WdfWaitLockRelease(dev->IoLock);

                    if (ast != APPLE_ANE_OK) {
                        WdfObjectDelete(cb);
                    }
                }
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_FREE_SURFACE: {
        apple_ane_free_surface_t *req = (apple_ane_free_surface_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            if (req->reserved != 0u) {
                ast = APPLE_ANE_ERR_INVALID_ARG;
            } else {
                WDFCOMMONBUFFER cbToDelete = NULL;
                WdfWaitLockAcquire(dev->IoLock, NULL);
                APPLE_ANE_SURFACE *s = AppleAneFindSurface(dev, req->surface_handle);
                if (s == NULL) {
                    ast = APPLE_ANE_ERR_INVALID_HANDLE;
                } else {
                    BOOLEAN busy = FALSE;
                    WdfSpinLockAcquire(dev->Lock);
                    if (s->LastSubmitFence != 0ULL &&
                        !apple_ane_hw_is_fence_signaled(&dev->Hw, s->LastSubmitFence)) {
                        busy = TRUE;
                    }
                    WdfSpinLockRelease(dev->Lock);
                    if (busy) {
                        ast = APPLE_ANE_ERR_BUSY;
                    } else {
                        (void)apple_ane_dart_unmap(&dev->Hw.dart, s->Iova);
                        cbToDelete = s->CommonBuffer;
                        RtlZeroMemory(s, sizeof(*s));
                        if (dev->ActiveSurfaces > 0u) {
                            dev->ActiveSurfaces--;
                        }
                    }
                }
                WdfWaitLockRelease(dev->IoLock);
                if (cbToDelete != NULL) {
                    WdfObjectDelete(cbToDelete);
                }
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_SUBMIT_TASK: {
        apple_ane_submit_task_t *req = (apple_ane_submit_task_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            WdfWaitLockAcquire(dev->IoLock, NULL);
            WdfSpinLockAcquire(dev->Lock);
            if (dev->Hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                dev->Hw.state == APPLE_ANE_STATE_HW_GATED) {
                ast = APPLE_ANE_ERR_HW_GATED;
            } else if (req->binding_count == 0u ||
                       req->binding_count > APPLE_ANE_MAX_BIND_SURFACES) {
                ast = APPLE_ANE_ERR_OUT_OF_RANGE;
            } else {
                APPLE_ANE_SURFACE *prog = AppleAneFindSurface(dev, req->program_handle);
                APPLE_ANE_SURFACE *wts  = (req->weights_handle != 0u)
                                              ? AppleAneFindSurface(dev, req->weights_handle)
                                              : NULL;
                if (prog == NULL || (req->weights_handle != 0u && wts == NULL)) {
                    ast = APPLE_ANE_ERR_INVALID_HANDLE;
                } else if (((uint64_t)req->program_offset + (uint64_t)req->program_size) > prog->ActualSize) {
                    ast = APPLE_ANE_ERR_OUT_OF_RANGE;
                } else {
                    apple_ane_task_params_t tp;
                    APPLE_ANE_SURFACE *boundSurfs[APPLE_ANE_MAX_BIND_SURFACES];
                    RtlZeroMemory(&tp, sizeof(tp));
                    RtlZeroMemory(boundSurfs, sizeof(boundSurfs));
                    tp.queue_id      = req->queue_id;
                    tp.task_flags    = req->task_flags;
                    tp.program_iova  = prog->Iova + req->program_offset;
                    tp.program_size  = req->program_size;
                    tp.weights_iova  = (wts != NULL) ? wts->Iova : 0ULL;
                    tp.td_count      = req->td_count;
                    tp.binding_count = req->binding_count;

                    for (uint32_t i = 0u; i < req->binding_count; ++i) {
                        APPLE_ANE_SURFACE *bs = AppleAneFindSurface(dev, req->bindings[i].surface_handle);
                        if (bs == NULL) {
                            ast = APPLE_ANE_ERR_INVALID_HANDLE;
                            break;
                        }
                        if ((uint64_t)req->bindings[i].byte_offset >= bs->ActualSize) {
                            ast = APPLE_ANE_ERR_OUT_OF_RANGE;
                            break;
                        }
                        boundSurfs[i]       = bs;
                        tp.binding_iovas[i] = bs->Iova + req->bindings[i].byte_offset;
                    }

                    if (ast == APPLE_ANE_OK) {
                        uint64_t fence = 0ULL;
                        ast = apple_ane_hw_submit_task(&dev->Hw, &tp, AppleAneNowMs(), &fence);
                        if (ast == APPLE_ANE_OK) {
                            req->out_fence_value = fence;
                            if (fence > prog->LastSubmitFence) prog->LastSubmitFence = fence;
                            if (wts != NULL && fence > wts->LastSubmitFence) wts->LastSubmitFence = fence;
                            for (uint32_t i = 0u; i < req->binding_count; ++i) {
                                if (boundSurfs[i] != NULL && fence > boundSurfs[i]->LastSubmitFence) {
                                    boundSurfs[i]->LastSubmitFence = fence;
                                }
                            }
                        }
                    }
                }
            }
            WdfSpinLockRelease(dev->Lock);
            WdfWaitLockRelease(dev->IoLock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_WAIT_FENCE: {
        apple_ane_wait_fence_t *req = (apple_ane_wait_fence_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            if (req->reserved != 0u) {
                ast = APPLE_ANE_ERR_INVALID_ARG;
            } else {
                uint32_t timeout_ms = (req->timeout_ms > APPLE_ANE_MAX_WAIT_TIMEOUT_MS)
                                          ? APPLE_ANE_MAX_WAIT_TIMEOUT_MS
                                          : req->timeout_ms;
                uint64_t start_ms = AppleAneNowMs();
                bool signaled = false;

                for (;;) {
                    bool reset_done = false;
                    apple_ane_status_t wd_st = APPLE_ANE_OK;
                    uint64_t failed_fence = 0ULL;
                    KeClearEvent(&dev->FenceEvent);
                    WdfSpinLockAcquire(dev->Lock);
                    signaled = apple_ane_hw_is_fence_signaled(&dev->Hw, req->fence_value);
                    if (!signaled) {
                        wd_st = apple_ane_hw_check_watchdog(&dev->Hw, AppleAneNowMs(), &reset_done);
                        signaled = apple_ane_hw_is_fence_signaled(&dev->Hw, req->fence_value);
                    }
                    failed_fence         = dev->Hw.last_failed_fence;
                    req->completed_fence = dev->Hw.completed_fence;
                    req->hw_state        = (uint32_t)dev->Hw.state;
                    WdfSpinLockRelease(dev->Lock);

                    if (wd_st != APPLE_ANE_OK) {
                        req->signaled = 0u;
                        ast = wd_st;
                        break;
                    }
                    if (signaled) {
                        if (req->fence_value <= failed_fence) {
                            req->signaled = 0u;
                            ast = APPLE_ANE_ERR_HW_FAULT;
                        } else {
                            req->signaled = 1u;
                            ast = APPLE_ANE_OK;
                        }
                        break;
                    }
                    if (timeout_ms == 0u || (AppleAneNowMs() - start_ms) >= timeout_ms) {
                        req->signaled = 0u;
                        ast = APPLE_ANE_ERR_TIMEOUT;
                        break;
                    }
                    {
                        LARGE_INTEGER wait10ms;
                        wait10ms.QuadPart = -100000LL; /* 10 ms bounded wait slice */
                        (void)KeWaitForSingleObject(&dev->FenceEvent, Executive,
                                                    KernelMode, FALSE, &wait10ms);
                    }
                }
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_GET_STATS: {
        apple_ane_stats_t *req = (apple_ane_stats_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            WdfSpinLockAcquire(dev->Lock);
            apple_ane_hw_fill_stats(&dev->Hw, dev->ActiveSurfaces, req);
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_WRITE_SURFACE: {
        apple_ane_surface_xfer_t *req = (apple_ane_surface_xfer_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            uint32_t handle = req->surface_handle;
            uint64_t xferOff = req->offset;
            uint64_t xferLen = req->length;
            req->bytes_copied = 0ULL;
            if (req->hdr.flags != 0u || req->reserved != 0u || handle == 0u || xferLen == 0ULL) {
                ast = APPLE_ANE_ERR_INVALID_ARG;
            } else {
                WdfWaitLockAcquire(dev->IoLock, NULL);
                if (dev->Hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                    dev->Hw.state == APPLE_ANE_STATE_HW_GATED) {
                    ast = APPLE_ANE_ERR_HW_GATED;
                } else if (dev->Hw.state == APPLE_ANE_STATE_FAULTED) {
                    ast = APPLE_ANE_ERR_HW_FAULT;
                } else if (!dev->Hw.dart.initialized) {
                    ast = APPLE_ANE_ERR_STATE;
                } else {
                    APPLE_ANE_SURFACE *s = AppleAneFindSurface(dev, handle);
                    if (s == NULL || s->CommonBuffer == NULL || s->CpuVa == NULL) {
                        ast = APPLE_ANE_ERR_INVALID_HANDLE;
                    } else {
                        ast = apple_ane_validate_surface_xfer(req, s->ActualSize,
                                                              inLen, outLen, true);
                        if (ast == APPLE_ANE_OK) {
                            const uint8_t *src = (const uint8_t *)inBuf + sizeof(*req);
                            uint8_t *dst = (uint8_t *)s->CpuVa + xferOff;
                            RtlCopyMemory(dst, src, (SIZE_T)xferLen);
                            KeMemoryBarrier();
                            req->bytes_copied = xferLen;
                        }
                    }
                }
                WdfWaitLockRelease(dev->IoLock);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    case IOCTL_APPLE_ANE_READ_SURFACE: {
        apple_ane_surface_xfer_t *req = (apple_ane_surface_xfer_t *)outBuf;
        if (outLen < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ast = apple_ane_validate_ioctl_hdr(&req->hdr, inLen, sizeof(*req));
        if (ast == APPLE_ANE_OK) {
            uint32_t handle = req->surface_handle;
            uint64_t xferOff = req->offset;
            uint64_t xferLen = req->length;
            req->bytes_copied = 0ULL;
            bytesReturned = sizeof(*req);
            if (req->hdr.flags != 0u || req->reserved != 0u || handle == 0u || xferLen == 0ULL) {
                ast = APPLE_ANE_ERR_INVALID_ARG;
            } else {
                WdfWaitLockAcquire(dev->IoLock, NULL);
                if (dev->Hw.state == APPLE_ANE_STATE_STUB_ACPI ||
                    dev->Hw.state == APPLE_ANE_STATE_HW_GATED) {
                    ast = APPLE_ANE_ERR_HW_GATED;
                } else if (dev->Hw.state == APPLE_ANE_STATE_FAULTED) {
                    ast = APPLE_ANE_ERR_HW_FAULT;
                } else if (!dev->Hw.dart.initialized) {
                    ast = APPLE_ANE_ERR_STATE;
                } else {
                    APPLE_ANE_SURFACE *s = AppleAneFindSurface(dev, handle);
                    if (s == NULL || s->CommonBuffer == NULL || s->CpuVa == NULL) {
                        ast = APPLE_ANE_ERR_INVALID_HANDLE;
                    } else {
                        ast = apple_ane_validate_surface_xfer(req, s->ActualSize,
                                                              inLen, outLen, false);
                        if (ast == APPLE_ANE_OK) {
                            const uint8_t *src = (const uint8_t *)s->CpuVa + xferOff;
                            uint8_t *dst = (uint8_t *)outBuf + sizeof(*req);
                            KeMemoryBarrier();
                            RtlCopyMemory(dst, src, (SIZE_T)xferLen);
                            req->bytes_copied = xferLen;
                            bytesReturned = sizeof(*req) + (size_t)xferLen;
                        }
                    }
                }
                WdfWaitLockRelease(dev->IoLock);
            }
        }
        req->hdr.status = (int32_t)ast;
        break;
    }

    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    WdfRequestCompleteWithInformation(Request, AppleAneStatusToNt(ast), bytesReturned);
}

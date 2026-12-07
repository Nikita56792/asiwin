/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_kmdf.c - Apple Silicon Hardware Media Engine Windows 11 ARM64 KMDF Driver
 *
 * Target Hardware: ACPI\APM08112 (Apple M2 T8112), ACPI\APM08132 (M4),
 *                  ACPI\APM06040 (M4 Pro), ACPI\APM06041 (M4 Max),
 *                  ACPI\APM08103 (M1), generic ACPI\APPL000E.
 *
 * Responsibilities:
 *   1. KMDF 1.33 PnP / Power lifecycle (`EvtDevicePrepareHardware`, `D0Entry`, `D0Exit`).
 *   2. Maps ACPI-provided MMIO windows (`AVD0`, `DART-AVD`, `AVE0`, `DART-AVE`,
 *      `AJP0/1`, `PMGR`) and connects EL2-remapped GICv3 interrupts (`SPI 719..721`).
 *   3. Allocates 16 KiB-aligned 64-bit DMA buffers (safe above 32 GiB / 1 TB) and
 *      maps them through DART-T8110/T8020 without ever trusting raw user pointers.
 *   4. Exposes `\\.\AppleMedia` and validates/dispatches all frozen
 *      `IOCTL_APPLE_MEDIA_*` opcodes to the freestanding C11 AVD/AVE/AJP cores.
 *
 * Phase-1 WDK Scaffold: compiles cleanly with Windows 11 WDK (ARM64 KMDF 1.33).
 * Zero FPU, zero banned CRT calls, zero raw user pointers.
 */

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "../include/apple_media_ioctl.h"
#include "../core/apple_media_soc.h"
#include "../core/apple_avd.h"
#include "../core/apple_ave.h"

/* {A4E1D210-6B47-4E91-9C2F-8112414D4544} — matches AppleMedia.inf */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_MEDIA,
            0xA4E1D210u, 0x6B47u, 0x4E91u,
            0x9Cu, 0x2Fu, 0x81u, 0x12u, 0x41u, 0x4Du, 0x45u, 0x44u);

#define APPLE_MEDIA_MAX_MMIO_BANKS 24u
#define APPLE_MEDIA_MAX_WDF_IRQS   4u
#define APPLE_MEDIA_DART_PTE_PAGES 4096u /* 64 MiB default IOVA aperture per DART */

typedef struct _APPLE_MEDIA_MMIO_MAP {
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
    ULONG            Length;
    BOOLEAN          Mapped;
} APPLE_MEDIA_MMIO_MAP;

typedef struct _APPLE_MEDIA_SESSION {
    BOOLEAN                 InUse;
    uint32_t                Handle;
    apple_media_engine_t    Engine;
    apple_media_codec_t     Codec;
    apple_media_direction_t Direction;
    apple_media_pixfmt_t    PixFmt;
    uint32_t                Width;
    uint32_t                Height;
    uint32_t                Stride;
    uint32_t                FpsNum;
    uint32_t                FpsDen;
} APPLE_MEDIA_SESSION;

typedef struct _APPLE_MEDIA_BUFFER {
    BOOLEAN              InUse;
    uint32_t             Handle;
    uint32_t             SessionHandle;
    uint32_t             UsageFlags;
    uint32_t             DartSid;
    apple_media_engine_t Engine;
    WDFCOMMONBUFFER      CommonBuffer;
    PVOID                CpuVa;
    PHYSICAL_ADDRESS     PhysAddr;
    uint64_t             Iova;
    uint64_t             ActualSize;
} APPLE_MEDIA_BUFFER;

typedef struct _APPLE_MEDIA_DEVICE_CTX {
    WDFDEVICE                       Device;
    WDFDMAENABLER                   DmaEnabler;
    WDFSPINLOCK                     Lock;
    WDFINTERRUPT                    Interrupts[APPLE_MEDIA_MAX_WDF_IRQS];
    ULONG                           InterruptCount;
    const apple_media_soc_profile_t *Soc;
    APPLE_MEDIA_MMIO_MAP            Banks[APPLE_MEDIA_MAX_MMIO_BANKS];

    /* 16 KiB-aligned DART L2 PTE backing tables */
    WDFCOMMONBUFFER                 AvdPteBuf;
    WDFCOMMONBUFFER                 AvePteBuf;
    WDFCOMMONBUFFER                 Ajp0PteBuf;
    WDFCOMMONBUFFER                 Ajp1PteBuf;

    /* Freestanding C11 core engine instances */
    apple_avd_engine_t              Avd;
    apple_ave_engine_t              Ave;
    apple_ajp_engine_t              Ajp;
    BOOLEAN                         AvdReady;
    BOOLEAN                         AveReady;
    BOOLEAN                         AjpReady;

    /* Session & buffer tables (opaque handles, zero userptrs) */
    uint32_t                        NextSessionHandle;
    uint32_t                        NextBufferHandle;
    uint32_t                        ActiveSessions;
    uint32_t                        ActiveBuffers;
    APPLE_MEDIA_SESSION             Sessions[APPLE_MEDIA_MAX_SESSIONS];
    APPLE_MEDIA_BUFFER              Buffers[APPLE_MEDIA_MAX_BUFFERS];
} APPLE_MEDIA_DEVICE_CTX, *PAPPLE_MEDIA_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_MEDIA_DEVICE_CTX, AppleMediaGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleMediaEvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleMediaEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleMediaEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleMediaEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleMediaEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR AppleMediaEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleMediaEvtInterruptDpc;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleMediaEvtIoDeviceControl;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, AppleMediaEvtDriverDeviceAdd)
#pragma alloc_text(PAGE, AppleMediaEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, AppleMediaEvtDeviceReleaseHardware)
#endif

/* ==========================================================================
 * Helpers: Status Conversion & MMIO Callbacks for Freestanding Core
 * ========================================================================== */

static NTSTATUS AppleMediaStatusToNt(apple_media_status_t st)
{
    switch (st) {
    case APPLE_MEDIA_OK:                   return STATUS_SUCCESS;
    case APPLE_MEDIA_ERR_INVALID_ARG:      return STATUS_INVALID_PARAMETER;
    case APPLE_MEDIA_ERR_BAD_MAGIC:        return STATUS_INVALID_PARAMETER;
    case APPLE_MEDIA_ERR_BAD_VERSION:      return STATUS_REVISION_MISMATCH;
    case APPLE_MEDIA_ERR_BUFFER_TOO_SMALL: return STATUS_BUFFER_TOO_SMALL;
    case APPLE_MEDIA_ERR_UNSUPPORTED:      return STATUS_NOT_SUPPORTED;
    case APPLE_MEDIA_ERR_INVALID_HANDLE:   return STATUS_INVALID_HANDLE;
    case APPLE_MEDIA_ERR_NO_MEMORY:        return STATUS_INSUFFICIENT_RESOURCES;
    case APPLE_MEDIA_ERR_OUT_OF_RANGE:     return STATUS_INVALID_PARAMETER;
    case APPLE_MEDIA_ERR_MISALIGNED:       return STATUS_DATATYPE_MISALIGNMENT;
    case APPLE_MEDIA_ERR_BUSY:             return STATUS_DEVICE_BUSY;
    case APPLE_MEDIA_ERR_TIMEOUT:          return STATUS_IO_TIMEOUT;
    case APPLE_MEDIA_ERR_STATE:            return STATUS_INVALID_DEVICE_STATE;
    case APPLE_MEDIA_ERR_HW_FAULT:         return STATUS_DEVICE_HARDWARE_ERROR;
    case APPLE_MEDIA_ERR_BITSTREAM:        return STATUS_DATA_ERROR;
    case APPLE_MEDIA_ERR_NO_HW:            return STATUS_DEVICE_DOES_NOT_EXIST;
    default:                               return STATUS_UNSUCCESSFUL;
    }
}

static uint64_t AppleMediaNowMs(VOID)
{
    ULONGLONG ticks = KeQueryInterruptTime();
    return (uint64_t)(ticks / 10000ULL);
}

static uint32_t AppleMediaMmioRead32(void *ctx, uint32_t bank, uint32_t offset)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_MEDIA_MAX_MMIO_BANKS ||
        !dev->Banks[bank].Mapped || (offset + sizeof(ULONG)) > dev->Banks[bank].Length) {
        return 0u;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)dev->Banks[bank].Va + offset));
}

static void AppleMediaMmioWrite32(void *ctx, uint32_t bank, uint32_t offset, uint32_t val)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_MEDIA_MAX_MMIO_BANKS ||
        !dev->Banks[bank].Mapped || (offset + sizeof(ULONG)) > dev->Banks[bank].Length) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)dev->Banks[bank].Va + offset), val);
}

static uint64_t AppleMediaMmioRead64(void *ctx, uint32_t bank, uint32_t offset)
{
    uint32_t lo = AppleMediaMmioRead32(ctx, bank, offset);
    uint32_t hi = AppleMediaMmioRead32(ctx, bank, offset + 4u);
    return (uint64_t)lo | ((uint64_t)hi << 32u);
}

static void AppleMediaMmioWrite64(void *ctx, uint32_t bank, uint32_t offset, uint64_t val)
{
    AppleMediaMmioWrite32(ctx, bank, offset, (uint32_t)(val & 0xFFFFFFFFULL));
    AppleMediaMmioWrite32(ctx, bank, offset + 4u, (uint32_t)(val >> 32u));
}

static void AppleMediaUdelay(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor((us > 50u) ? 50u : us);
}

static apple_media_status_t AppleMediaValidateHdr(const apple_media_ioctl_hdr_t *hdr,
                                                  size_t actual_size,
                                                  size_t expected_size)
{
    if (hdr == NULL || actual_size < expected_size) {
        return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
    }
    if (hdr->magic != APPLE_MEDIA_IOCTL_MAGIC) {
        return APPLE_MEDIA_ERR_BAD_MAGIC;
    }
    if (hdr->abi_version != APPLE_MEDIA_ABI_VERSION) {
        return APPLE_MEDIA_ERR_BAD_VERSION;
    }
    if (hdr->struct_size != (uint32_t)expected_size || hdr->reserved != 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    return APPLE_MEDIA_OK;
}

static APPLE_MEDIA_SESSION *AppleMediaFindSession(PAPPLE_MEDIA_DEVICE_CTX dev, uint32_t handle)
{
    if (handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
        if (dev->Sessions[i].InUse && dev->Sessions[i].Handle == handle) {
            return &dev->Sessions[i];
        }
    }
    return NULL;
}

static APPLE_MEDIA_BUFFER *AppleMediaFindBuffer(PAPPLE_MEDIA_DEVICE_CTX dev,
                                                uint32_t session_handle,
                                                uint32_t buf_handle)
{
    if (buf_handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
        if (dev->Buffers[i].InUse &&
            dev->Buffers[i].Handle == buf_handle &&
            dev->Buffers[i].SessionHandle == session_handle) {
            return &dev->Buffers[i];
        }
    }
    return NULL;
}

/* ==========================================================================
 * SoC Hardware ID Detection (ACPI\APM08112 / APM08132 / APM06040 / APM06041)
 * ========================================================================== */

static const apple_media_soc_profile_t *AppleMediaDetectSocFromHardwareId(_In_ WDFDEVICE Device)
{
    WDFMEMORY mem = NULL;
    NTSTATUS status;
    const apple_media_soc_profile_t *soc = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);

    status = WdfDeviceAllocAndQueryProperty(Device,
                                            DevicePropertyHardwareID,
                                            PagedPool,
                                            WDF_NO_OBJECT_ATTRIBUTES,
                                            &mem);
    if (NT_SUCCESS(status) && mem != NULL) {
        size_t bytes = 0u;
        const WCHAR *wbuf = (const WCHAR *)WdfMemoryGetBuffer(mem, &bytes);
        size_t wchars = bytes / sizeof(WCHAR);
        char asciiBuf[128];
        size_t out = 0u;

        if (wbuf != NULL) {
            for (size_t i = 0u; i < wchars && (out + 1u) < sizeof(asciiBuf); ++i) {
                WCHAR ch = wbuf[i];
                if (ch == L'\0') {
                    asciiBuf[out++] = ' ';
                } else if (ch >= 0x20u && ch < 0x7Fu) {
                    asciiBuf[out++] = (char)ch;
                }
            }
        }
        asciiBuf[out] = '\0';

        {
            const apple_media_soc_profile_t *matched = apple_media_soc_find_by_hid(asciiBuf);
            if (matched != NULL) {
                soc = matched;
            }
        }
        WdfObjectDelete(mem);
    }
    return soc;
}

/* ==========================================================================
 * DriverEntry & PnP / Power Callbacks
 * ========================================================================== */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AppleMediaEvtDriverDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS AppleMediaEvtDriverDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE device;
    PAPPLE_MEDIA_DEVICE_CTX dev;
    DECLARE_CONST_UNICODE_STRING(ntName, APPLE_MEDIA_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, APPLE_MEDIA_DOS_DEVICE_NAME);

    PAGED_CODE();
    UNREFERENCED_PARAMETER(Driver);

    status = WdfDeviceInitAssignName(DeviceInit, &ntName);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleMediaEvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleMediaEvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleMediaEvtDeviceD0Entry;
    pnp.EvtDeviceD0Exit          = AppleMediaEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_MEDIA_DEVICE_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    dev = AppleMediaGetContext(device);
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Device            = device;
    dev->NextSessionHandle = 1u;
    dev->NextBufferHandle  = 1u;
    /* Detect SoC dynamically from ACPI HardwareID (safe fallback to T8112) */
    dev->Soc = AppleMediaDetectSocFromHardwareId(device);

    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 64-bit Scatter/Gather DMA Enabler (Apple Silicon DRAM can live >32 GiB / >1 TB) */
    {
        WDF_DMA_ENABLER_CONFIG dmaCfg;
        WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfileScatterGather64Duplex, 64u * 1024u * 1024u);
        WdfDeviceSetAlignmentRequirement(device, APPLE_MEDIA_PAGE_SIZE - 1u);
        status = WdfDmaEnablerCreate(device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &dev->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    status = WdfDeviceCreateSymbolicLink(device, &dosName);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_MEDIA, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = AppleMediaEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    return status;
}

static NTSTATUS AppleMediaMapMmioWindow(PAPPLE_MEDIA_DEVICE_CTX dev,
                                        uint32_t bank,
                                        PHYSICAL_ADDRESS pa,
                                        ULONG len)
{
    PVOID va;
    if (bank >= APPLE_MEDIA_MAX_MMIO_BANKS || len == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    va = MmMapIoSpaceEx(pa, len, PAGE_READWRITE | PAGE_NOCACHE);
    if (va == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    dev->Banks[bank].Va     = va;
    dev->Banks[bank].Pa     = pa;
    dev->Banks[bank].Length = len;
    dev->Banks[bank].Mapped = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleMediaAllocPteTable(PAPPLE_MEDIA_DEVICE_CTX dev,
                                        WDFCOMMONBUFFER *outBuf,
                                        uint64_t **outVa,
                                        uint64_t *outPa)
{
    NTSTATUS st;
    SIZE_T bytes = (SIZE_T)APPLE_MEDIA_DART_PTE_PAGES * sizeof(uint64_t);
    st = WdfCommonBufferCreate(dev->DmaEnabler, bytes, WDF_NO_OBJECT_ATTRIBUTES, outBuf);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    *outVa = (uint64_t *)WdfCommonBufferGetAlignedVirtualAddress(*outBuf);
    *outPa = (uint64_t)WdfCommonBufferGetAlignedLogicalAddress(*outBuf).QuadPart;
    RtlZeroMemory(*outVa, bytes);
    return STATUS_SUCCESS;
}

NTSTATUS AppleMediaEvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                                            _In_ WDFCMRESLIST ResourcesRaw,
                                            _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(Device);
    ULONG count;
    ULONG memIdx = 0u;
    apple_media_mmio_ops_t ops;
    uint64_t *avdPte = NULL, *avePte = NULL, *ajp0Pte = NULL, *ajp1Pte = NULL;
    uint64_t avdL1 = 0ULL, aveL1 = 0ULL, ajp0L1 = 0ULL, ajp1L1 = 0ULL;
    NTSTATUS status;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesRaw);

    /* Re-verify SoC profile from ACPI HardwareID before matching physical BARs */
    dev->Soc = AppleMediaDetectSocFromHardwareId(Device);
    if (dev->Soc == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Match translated ACPI Memory32Fixed / QWordMemory resources against live SoC windows */
    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (ULONG i = 0u; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc->Type == CmResourceTypeMemory) {
            uint64_t pa = (uint64_t)desc->u.Memory.Start.QuadPart;
            ULONG len   = desc->u.Memory.Length;
            if (pa == dev->Soc->avd.aperture_base && len >= (dev->Soc->avd.ctrl_off + dev->Soc->avd.ctrl_size)) {
                /* Slice unified AVD aperture into sub-banks matching apple_avd_desc_t */
                PHYSICAL_ADDRESS sub;
                sub.QuadPart = (LONGLONG)(pa + dev->Soc->avd.piodma_off);
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVD_PIODMA, sub, dev->Soc->avd.piodma_size);
                sub.QuadPart = (LONGLONG)(pa + dev->Soc->avd.code_off);
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVD_CODE, sub, dev->Soc->avd.code_size);
                sub.QuadPart = (LONGLONG)(pa + dev->Soc->avd.sram_off);
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVD_SRAM, sub, dev->Soc->avd.sram_size);
                sub.QuadPart = (LONGLONG)(pa + dev->Soc->avd.mbox_off);
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVD_MBOX, sub, dev->Soc->avd.mbox_size);
                sub.QuadPart = (LONGLONG)(pa + dev->Soc->avd.ctrl_off);
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVD_CTRL, sub, dev->Soc->avd.ctrl_size);
            } else if (pa == dev->Soc->avd.dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVD, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.reg_count >= 3u && pa == dev->Soc->ave.regs[0].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE_CORE, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.reg_count >= 3u && pa == dev->Soc->ave.regs[1].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE_SRAM, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.reg_count >= 3u && pa == dev->Soc->ave.regs[2].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE_MBOX, desc->u.Memory.Start, len);
            } else if (pa == dev->Soc->ave.dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVE, desc->u.Memory.Start, len);
            } else if (pa == dev->Soc->ajp.units[0].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AJP0, desc->u.Memory.Start, len);
            } else if (pa == dev->Soc->ajp.units[0].dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AJP0, desc->u.Memory.Start, len);
            } else if (dev->Soc->ajp.unit_count > 1u && pa == dev->Soc->ajp.units[1].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AJP1, desc->u.Memory.Start, len);
            } else if (dev->Soc->ajp.unit_count > 1u && pa == dev->Soc->ajp.units[1].dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AJP1, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.reg1_count >= 3u && pa == dev->Soc->ave.regs1[0].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE1_CORE, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.reg1_count >= 3u && pa == dev->Soc->ave.regs1[1].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE1_SRAM, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.reg1_count >= 3u && pa == dev->Soc->ave.regs1[2].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE1_MBOX, desc->u.Memory.Start, len);
            } else if (dev->Soc->ave.dart1.phys_base != 0ULL && pa == dev->Soc->ave.dart1.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVE1, desc->u.Memory.Start, len);
            } else if (pa == dev->Soc->pmgr_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR, desc->u.Memory.Start, len);
                if (!dev->Banks[APPLE_MEDIA_BANK_PMGR_VENC].Mapped &&
                    dev->Soc->pmgr_venc_base > pa &&
                    (dev->Soc->pmgr_venc_base - pa) < (uint64_t)len) {
                    uint64_t vencOff = dev->Soc->pmgr_venc_base - pa;
                    ULONG vencLen = len - (ULONG)vencOff;
                    PHYSICAL_ADDRESS vencPa;
                    vencPa.QuadPart = (LONGLONG)dev->Soc->pmgr_venc_base;
                    (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR_VENC, vencPa, vencLen);
                }
            } else if (pa == dev->Soc->pmgr_venc_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR_VENC, desc->u.Memory.Start, len);
            } else if (dev->Soc->pmgr_sys_base != 0ULL && pa == dev->Soc->pmgr_sys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR_SYS, desc->u.Memory.Start, len);
            }
            memIdx++;
        } else if (desc->Type == CmResourceTypeInterrupt && dev->InterruptCount < APPLE_MEDIA_MAX_WDF_IRQS) {
            WDF_INTERRUPT_CONFIG icfg;
            WDF_INTERRUPT_CONFIG_INIT(&icfg, AppleMediaEvtInterruptIsr, AppleMediaEvtInterruptDpc);
            icfg.InterruptRaw        = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
            icfg.InterruptTranslated = desc;
            status = WdfInterruptCreate(Device, &icfg, WDF_NO_OBJECT_ATTRIBUTES,
                                        &dev->Interrupts[dev->InterruptCount]);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            dev->InterruptCount++;
        }
    }
    UNREFERENCED_PARAMETER(memIdx);

    status = AppleMediaAllocPteTable(dev, &dev->AvdPteBuf, &avdPte, &avdL1);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = AppleMediaAllocPteTable(dev, &dev->AvePteBuf, &avePte, &aveL1);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = AppleMediaAllocPteTable(dev, &dev->Ajp0PteBuf, &ajp0Pte, &ajp0L1);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = AppleMediaAllocPteTable(dev, &dev->Ajp1PteBuf, &ajp1Pte, &ajp1L1);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ops.ctx     = dev;
    ops.read32  = AppleMediaMmioRead32;
    ops.write32 = AppleMediaMmioWrite32;
    ops.read64  = AppleMediaMmioRead64;
    ops.write64 = AppleMediaMmioWrite64;
    ops.udelay  = AppleMediaUdelay;

    (void)apple_avd_init(&dev->Avd, dev->Soc, &ops, avdPte, APPLE_MEDIA_DART_PTE_PAGES, avdL1);
    (void)apple_ave_init(&dev->Ave, dev->Soc, &ops, avePte, APPLE_MEDIA_DART_PTE_PAGES, aveL1);
    (void)apple_ajp_init(&dev->Ajp, dev->Soc, &ops,
                         ajp0Pte, APPLE_MEDIA_DART_PTE_PAGES, ajp0L1,
                         ajp1Pte, APPLE_MEDIA_DART_PTE_PAGES, ajp1L1);
    return STATUS_SUCCESS;
}

NTSTATUS AppleMediaEvtDeviceReleaseHardware(_In_ WDFDEVICE Device,
                                            _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(Device);
    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
        if (dev->Buffers[i].InUse && dev->Buffers[i].CommonBuffer != NULL) {
            WdfObjectDelete(dev->Buffers[i].CommonBuffer);
            dev->Buffers[i].InUse = FALSE;
        }
    }
    for (uint32_t b = 0u; b < APPLE_MEDIA_MAX_MMIO_BANKS; ++b) {
        if (dev->Banks[b].Mapped && dev->Banks[b].Va != NULL) {
            MmUnmapIoSpace(dev->Banks[b].Va, dev->Banks[b].Length);
            dev->Banks[b].Mapped = FALSE;
            dev->Banks[b].Va     = NULL;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleMediaEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PrevState)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(Device);
    UNREFERENCED_PARAMETER(PrevState);

    if (dev->Banks[APPLE_MEDIA_BANK_AVD_CTRL].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_DART_AVD].Mapped) {
        dev->AvdReady = (apple_avd_power_on(&dev->Avd) == APPLE_MEDIA_OK);
    }
    if (dev->Banks[APPLE_MEDIA_BANK_AJP0].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_DART_AJP0].Mapped) {
        dev->AjpReady = (apple_ajp_power_on(&dev->Ajp) == APPLE_MEDIA_OK);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleMediaEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(Device);
    UNREFERENCED_PARAMETER(TargetState);

    if (dev->AvdReady) {
        (void)apple_avd_power_off(&dev->Avd);
        dev->AvdReady = FALSE;
    }
    if (dev->AveReady) {
        (void)apple_ave_power_off(&dev->Ave);
        dev->AveReady = FALSE;
    }
    if (dev->AjpReady) {
        (void)apple_ajp_power_off(&dev->Ajp);
        dev->AjpReady = FALSE;
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Interrupt Service Routine & Deferred Procedure Call
 * ========================================================================== */

BOOLEAN AppleMediaEvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageID);

    if (!dev->AvdReady && !dev->AveReady && !dev->AjpReady) {
        return FALSE;
    }
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AppleMediaEvtInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(AssociatedObject);
    uint32_t completed = 0u;
    bool ajp_done = false;
    UNREFERENCED_PARAMETER(Interrupt);

    WdfSpinLockAcquire(dev->Lock);
    if (dev->AvdReady) {
        (void)apple_avd_handle_irq(&dev->Avd, &completed);
    }
    if (dev->AveReady) {
        (void)apple_ave_handle_irq(&dev->Ave, &completed);
    }
    if (dev->AjpReady) {
        for (uint32_t u = 0u; u < dev->Ajp.unit_count; ++u) {
            (void)apple_ajp_handle_irq(&dev->Ajp, u, &ajp_done);
        }
    }
    WdfSpinLockRelease(dev->Lock);
}

/* ==========================================================================
 * Frozen KM <-> UM IOCTL Dispatcher (`IOCTL_APPLE_MEDIA_*`)
 * ========================================================================== */

VOID AppleMediaEvtIoDeviceControl(_In_ WDFQUEUE Queue,
                                  _In_ WDFREQUEST Request,
                                  _In_ size_t OutputBufferLength,
                                  _In_ size_t InputBufferLength,
                                  _In_ ULONG IoControlCode)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(WdfIoQueueGetDevice(Queue));
    PVOID buf = NULL;
    size_t bufLen = 0u;
    size_t bytesReturned = 0u;
    NTSTATUS status;
    apple_media_status_t mst = APPLE_MEDIA_OK;

    /* METHOD_BUFFERED shares one probed system buffer for both input and output */
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(apple_media_ioctl_hdr_t), &buf, &bufLen);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    if (OutputBufferLength < bufLen) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_MEDIA_QUERY_CAPS: {
        apple_media_query_caps_t *req = (apple_media_query_caps_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            req->soc_id            = (uint32_t)dev->Soc->soc_id;
            req->avd_version       = dev->Soc->avd.avd_version;
            req->cap_flags         = dev->Soc->cap_flags;
            req->max_decode_width  = dev->Soc->max_decode_width;
            req->max_decode_height = dev->Soc->max_decode_height;
            req->max_encode_width  = dev->Soc->max_encode_width;
            req->max_encode_height = dev->Soc->max_encode_height;
            req->avd_engine_count  = 1u;
            req->ave_engine_count  = dev->Soc->ave.engine_count;
            req->ajp_engine_count  = dev->Soc->ajp.unit_count;
            req->apr_engine_count  = dev->Soc->apr.engine_count;
            req->dart_page_size    = APPLE_MEDIA_PAGE_SIZE;
            req->stride_alignment  = APPLE_MEDIA_STRIDE_ALIGN;
            req->hw_ready_mask     = (dev->AvdReady ? 1u : 0u) |
                                     (dev->AveReady ? 2u : 0u) |
                                     (dev->AjpReady ? 4u : 0u);
            req->reserved          = 0u;
            bytesReturned          = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_CREATE_SESSION: {
        apple_media_create_session_t *req = (apple_media_create_session_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            uint32_t stride = 0u, uv_off = 0u;
            uint64_t surf_sz = 0ULL;
            if (!apple_media_soc_supports_codec(dev->Soc,
                                                (apple_media_codec_t)req->codec,
                                                (apple_media_direction_t)req->direction)) {
                mst = APPLE_MEDIA_ERR_UNSUPPORTED;
            } else {
                mst = apple_ave_calc_surface_layout(req->width, req->height,
                                                    (apple_media_pixfmt_t)req->pixfmt,
                                                    &stride, &uv_off, &surf_sz);
            }
            if (mst == APPLE_MEDIA_OK) {
                WdfSpinLockAcquire(dev->Lock);
                mst = APPLE_MEDIA_ERR_NO_MEMORY;
                for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
                    if (!dev->Sessions[i].InUse) {
                        dev->Sessions[i].InUse     = TRUE;
                        dev->Sessions[i].Handle    = dev->NextSessionHandle++;
                        dev->Sessions[i].Engine    = (apple_media_engine_t)req->engine;
                        dev->Sessions[i].Codec     = (apple_media_codec_t)req->codec;
                        dev->Sessions[i].Direction = (apple_media_direction_t)req->direction;
                        dev->Sessions[i].PixFmt    = (apple_media_pixfmt_t)req->pixfmt;
                        dev->Sessions[i].Width     = req->width;
                        dev->Sessions[i].Height    = req->height;
                        dev->Sessions[i].Stride    = stride;
                        dev->Sessions[i].FpsNum    = (req->fps_num > 0u) ? req->fps_num : 30u;
                        dev->Sessions[i].FpsDen    = (req->fps_den > 0u) ? req->fps_den : 1u;
                        dev->ActiveSessions++;
                        req->session_handle        = dev->Sessions[i].Handle;
                        req->recommended_stride    = stride;
                        req->recommended_surf_size = surf_sz;
                        mst = APPLE_MEDIA_OK;
                        break;
                    }
                }
                WdfSpinLockRelease(dev->Lock);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_DESTROY_SESSION: {
        apple_media_destroy_session_t *req = (apple_media_destroy_session_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s = AppleMediaFindSession(dev, req->session_handle);
            if (s == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                s->InUse = FALSE;
                if (dev->ActiveSessions > 0u) {
                    dev->ActiveSessions--;
                }
            }
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_ALLOC_BUFFER: {
        apple_media_alloc_buffer_t *req = (apple_media_alloc_buffer_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            uint64_t aligned_sz = (req->size_bytes + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;
            if (aligned_sz == 0ULL || aligned_sz > (64ULL * 1024ULL * 1024ULL) ||
                (req->usage_flags & ~APPLE_MEDIA_BUF_FLAGS_MASK) != 0u) {
                mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else {
                WDFCOMMONBUFFER cb = NULL;
                status = WdfCommonBufferCreate(dev->DmaEnabler, (SIZE_T)aligned_sz,
                                               WDF_NO_OBJECT_ATTRIBUTES, &cb);
                if (!NT_SUCCESS(status)) {
                    mst = APPLE_MEDIA_ERR_NO_MEMORY;
                } else {
                    PHYSICAL_ADDRESS pa = WdfCommonBufferGetAlignedLogicalAddress(cb);
                    uint64_t iova = 0ULL;
                    WdfSpinLockAcquire(dev->Lock);
                    APPLE_MEDIA_SESSION *s = AppleMediaFindSession(dev, req->session_handle);
                    if (s == NULL) {
                        mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
                    } else {
                        apple_media_dart_t *dart = (s->Engine == APPLE_MEDIA_ENGINE_AVE)
                                                   ? &dev->Ave.dart : &dev->Avd.dart;
                        uint32_t sid = ((req->usage_flags & APPLE_MEDIA_BUF_CMD_INST) != 0u &&
                                        s->Engine == APPLE_MEDIA_ENGINE_AVD)
                                       ? AVD_DART_SID_ADSBUF : 0u;
                        mst = apple_media_dart_map(dart, sid, (uint64_t)pa.QuadPart,
                                                   aligned_sz, AMED_DART_PROT_RW, &iova);
                        if (mst == APPLE_MEDIA_OK) {
                            mst = APPLE_MEDIA_ERR_NO_MEMORY;
                            for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
                                if (!dev->Buffers[i].InUse) {
                                    dev->Buffers[i].InUse         = TRUE;
                                    dev->Buffers[i].Handle        = dev->NextBufferHandle++;
                                    dev->Buffers[i].SessionHandle = s->Handle;
                                    dev->Buffers[i].UsageFlags    = req->usage_flags;
                                    dev->Buffers[i].DartSid       = sid;
                                    dev->Buffers[i].Engine        = s->Engine;
                                    dev->Buffers[i].CommonBuffer  = cb;
                                    dev->Buffers[i].CpuVa         = WdfCommonBufferGetAlignedVirtualAddress(cb);
                                    dev->Buffers[i].PhysAddr      = pa;
                                    dev->Buffers[i].Iova          = iova;
                                    dev->Buffers[i].ActualSize    = aligned_sz;
                                    dev->ActiveBuffers++;
                                    req->buf_handle  = dev->Buffers[i].Handle;
                                    req->dart_sid    = sid;
                                    req->actual_size = aligned_sz;
                                    req->device_iova = iova;
                                    mst = APPLE_MEDIA_OK;
                                    break;
                                }
                            }
                            if (mst != APPLE_MEDIA_OK) {
                                (void)apple_media_dart_unmap(dart, iova);
                            }
                        }
                    }
                    WdfSpinLockRelease(dev->Lock);
                    if (mst != APPLE_MEDIA_OK) {
                        WdfObjectDelete(cb);
                    }
                }
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_FREE_BUFFER: {
        apple_media_free_buffer_t *req = (apple_media_free_buffer_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WDFCOMMONBUFFER cbToDelete = NULL;
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_BUFFER *b = AppleMediaFindBuffer(dev, req->session_handle, req->buf_handle);
            if (b == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                apple_media_dart_t *dart = (b->Engine == APPLE_MEDIA_ENGINE_AVE)
                                           ? &dev->Ave.dart : &dev->Avd.dart;
                (void)apple_media_dart_unmap(dart, b->Iova);
                cbToDelete = b->CommonBuffer;
                b->InUse   = FALSE;
                if (dev->ActiveBuffers > 0u) {
                    dev->ActiveBuffers--;
                }
            }
            WdfSpinLockRelease(dev->Lock);
            if (cbToDelete != NULL) {
                WdfObjectDelete(cbToDelete);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_SUBMIT_DECODE: {
        apple_media_submit_decode_t *req = (apple_media_submit_decode_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s  = AppleMediaFindSession(dev, req->session_handle);
            APPLE_MEDIA_BUFFER *bs  = AppleMediaFindBuffer(dev, req->session_handle, req->bitstream_buf_handle);
            APPLE_MEDIA_BUFFER *out = AppleMediaFindBuffer(dev, req->session_handle, req->output_buf_handle);
            if (s == NULL || bs == NULL || out == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (!dev->AvdReady) {
                mst = APPLE_MEDIA_ERR_NO_HW;
            } else if (req->ref_count > APPLE_MEDIA_MAX_DPB_REFS ||
                       ((uint64_t)req->bitstream_offset + (uint64_t)req->bitstream_length) > bs->ActualSize) {
                mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else {
                avd_decode_job_io_t io;
                avd_cm3_inst_stream_t inst;
                RtlZeroMemory(&io, sizeof(io));
                io.bitstream_iova = bs->Iova + req->bitstream_offset;
                io.bitstream_len  = req->bitstream_length;
                io.output_stride  = req->output_stride;
                io.output_y_iova  = out->Iova + req->output_y_offset;
                io.output_uv_iova = out->Iova + req->output_uv_offset;
                io.output_p010    = (req->decode_flags & APPLE_MEDIA_DEC_FLAG_OUTPUT_P010) != 0u;
                io.ref_count      = req->ref_count;
                for (uint32_t r = 0u; r < req->ref_count; ++r) {
                    APPLE_MEDIA_BUFFER *rb = AppleMediaFindBuffer(dev, req->session_handle, req->ref_buf_handles[r]);
                    io.ref_iovas[r] = (rb != NULL) ? rb->Iova : 0ULL;
                }
                /* Parse bitstream header from mapped kernel common buffer and build CM3 instruction stream */
                const uint8_t *bsPtr = (const uint8_t *)bs->CpuVa + req->bitstream_offset;
                if (s->Codec == APPLE_MEDIA_CODEC_VP9) {
                    avd_vp9_frame_hdr_t vhdr;
                    mst = apple_avd_parse_vp9_hdr(bsPtr, req->bitstream_length, &vhdr);
                    if (mst == APPLE_MEDIA_OK) {
                        mst = apple_avd_build_cm3_vp9_inst(&vhdr, &io, &inst);
                    }
                } else {
                    avd_nal_span_t nals[16];
                    uint32_t ncnt = 0u;
                    bool is_hevc = (s->Codec == APPLE_MEDIA_CODEC_HEVC);
                    mst = apple_avd_scan_annexb(bsPtr, req->bitstream_length, is_hevc, nals, 16u, &ncnt);
                    if (mst == APPLE_MEDIA_OK && is_hevc) {
                        avd_hevc_sps_t hsps;
                        RtlZeroMemory(&hsps, sizeof(hsps));
                        for (uint32_t k = 0u; k < ncnt; ++k) {
                            if (nals[k].nal_type == AVD_HEVC_NAL_SPS) {
                                mst = apple_avd_parse_hevc_sps(bsPtr + nals[k].offset, nals[k].length, &hsps);
                                break;
                            }
                        }
                        if (mst == APPLE_MEDIA_OK && hsps.valid) {
                            mst = apple_avd_build_cm3_h265_inst(&hsps, &io, &inst);
                        } else {
                            mst = APPLE_MEDIA_ERR_BITSTREAM;
                        }
                    } else if (mst == APPLE_MEDIA_OK) {
                        avd_h264_sps_t sps;
                        avd_h264_pps_t pps;
                        avd_h264_slice_hdr_t sl;
                        RtlZeroMemory(&sps, sizeof(sps));
                        RtlZeroMemory(&pps, sizeof(pps));
                        RtlZeroMemory(&sl, sizeof(sl));
                        for (uint32_t k = 0u; k < ncnt; ++k) {
                            if (nals[k].nal_type == AVD_H264_NAL_SPS) {
                                (void)apple_avd_parse_h264_sps(bsPtr + nals[k].offset, nals[k].length, &sps);
                            } else if (nals[k].nal_type == AVD_H264_NAL_PPS) {
                                (void)apple_avd_parse_h264_pps(bsPtr + nals[k].offset, nals[k].length, 1u, &pps);
                            } else if ((nals[k].nal_type == AVD_H264_NAL_IDR_SLICE ||
                                        nals[k].nal_type == AVD_H264_NAL_SLICE) && sps.valid && pps.valid) {
                                (void)apple_avd_parse_h264_slice_hdr(bsPtr + nals[k].offset, nals[k].length,
                                                                     &sps, &pps, &sl);
                            }
                        }
                        if (sps.valid && pps.valid && sl.valid) {
                            mst = apple_avd_build_cm3_h264_inst(&sps, &pps, &sl, &io, &inst);
                        } else {
                            mst = APPLE_MEDIA_ERR_BITSTREAM;
                        }
                    }
                }
                if (mst == APPLE_MEDIA_OK) {
                    mst = apple_avd_submit(&dev->Avd, s->Handle, &inst, AppleMediaNowMs(),
                                           &req->out_fence_value);
                }
            }
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_SUBMIT_ENCODE: {
        apple_media_submit_encode_t *req = (apple_media_submit_encode_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s   = AppleMediaFindSession(dev, req->session_handle);
            APPLE_MEDIA_BUFFER *inb  = AppleMediaFindBuffer(dev, req->session_handle, req->input_buf_handle);
            APPLE_MEDIA_BUFFER *outb = AppleMediaFindBuffer(dev, req->session_handle, req->output_buf_handle);
            if (s == NULL || inb == NULL || outb == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (!dev->AveReady) {
                mst = APPLE_MEDIA_ERR_NO_HW;
            } else {
                ave_surface_desc_t surf;
                ave_rc_params_t rc;
                ave_enc_cmd_packet_t cmd;
                RtlZeroMemory(&surf, sizeof(surf));
                RtlZeroMemory(&rc, sizeof(rc));
                surf.pixfmt      = s->PixFmt;
                surf.width       = s->Width;
                surf.height      = s->Height;
                surf.stride      = req->input_stride;
                surf.y_offset    = req->input_y_offset;
                surf.uv_offset   = req->input_uv_offset;
                surf.iova_base   = inb->Iova;
                surf.buffer_size = inb->ActualSize;

                rc.codec              = s->Codec;
                rc.rc_mode            = (apple_media_rc_mode_t)req->rc_mode;
                rc.width              = s->Width;
                rc.height             = s->Height;
                rc.fps_num            = s->FpsNum;
                rc.fps_den            = s->FpsDen;
                rc.target_bitrate_bps = req->target_bitrate_bps;
                rc.max_bitrate_bps    = req->max_bitrate_bps;
                rc.qp_init            = req->qp_value;
                rc.qp_min             = 12u;
                rc.qp_max             = 46u;
                rc.gop_length         = (req->gop_length > 0u) ? req->gop_length : 60u;
                rc.b_frame_count      = req->b_frame_count;
                rc.cabac_enable       = (req->encode_flags & APPLE_MEDIA_ENC_FLAG_CABAC) != 0u;
                rc.low_latency        = (req->encode_flags & APPLE_MEDIA_ENC_FLAG_LOW_LATENCY) != 0u;
                rc.force_idr          = (req->encode_flags & APPLE_MEDIA_ENC_FLAG_FORCE_IDR) != 0u;

                mst = apple_ave_pack_enc_cmd(dev->Soc, &surf, &rc, outb->Iova,
                                             req->output_max_bytes, &cmd);
                if (mst == APPLE_MEDIA_OK) {
                    mst = apple_ave_submit_encode(&dev->Ave, s->Handle, &cmd, AppleMediaNowMs(),
                                                  &req->out_fence_value);
                }
            }
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_WAIT_FENCE: {
        apple_media_wait_fence_t *req = (apple_media_wait_fence_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            bool sig = false;
            uint32_t enc_bytes = 0u;
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s = AppleMediaFindSession(dev, req->session_handle);
            if (s == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (s->Engine == APPLE_MEDIA_ENGINE_AVE) {
                (void)apple_ave_watchdog_check(&dev->Ave, AppleMediaNowMs());
                mst = apple_ave_check_fence(&dev->Ave, req->fence_value, &sig, &enc_bytes);
                req->completed_fence = dev->Ave.completed_fence;
                req->output_bytes    = enc_bytes;
            } else {
                (void)apple_avd_watchdog_check(&dev->Avd, AppleMediaNowMs());
                mst = apple_avd_check_fence(&dev->Avd, req->fence_value, &sig);
                req->completed_fence = dev->Avd.completed_fence;
                req->output_bytes    = 0u;
            }
            req->signaled = sig ? 1u : 0u;
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_GET_STATS: {
        apple_media_stats_t *req = (apple_media_stats_t *)buf;
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WdfSpinLockAcquire(dev->Lock);
            req->avd_frames_submitted = dev->Avd.frames_submitted;
            req->avd_frames_completed = dev->Avd.frames_completed;
            req->avd_watchdog_resets  = dev->Avd.watchdog_resets;
            req->ave_frames_submitted = dev->Ave.frames_submitted;
            req->ave_frames_completed = dev->Ave.frames_completed;
            req->ave_watchdog_resets  = dev->Ave.watchdog_resets;
            req->ajp_frames_completed = dev->Ajp.total_completed;
            req->dart_tlb_flushes     = dev->Avd.dart.tlb_flushes +
                                        dev->Ave.dart.tlb_flushes +
                                        dev->Ajp.units[0].dart.tlb_flushes +
                                        dev->Ajp.units[1].dart.tlb_flushes;
            req->total_irqs_serviced  = dev->Avd.irqs_serviced +
                                        dev->Ave.irqs_serviced +
                                        dev->Ajp.irqs_serviced;
            req->active_sessions      = dev->ActiveSessions;
            req->active_buffers       = dev->ActiveBuffers;
            WdfSpinLockRelease(dev->Lock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    WdfRequestCompleteWithInformation(Request, AppleMediaStatusToNt(mst), bytesReturned);
}

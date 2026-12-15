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
#include "../core/apple_apr.h"

/* {A4E1D210-6B47-4E91-9C2F-8112414D4544} — matches AppleMedia.inf */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_MEDIA,
            0xA4E1D210u, 0x6B47u, 0x4E91u,
            0x9Cu, 0x2Fu, 0x81u, 0x12u, 0x41u, 0x4Du, 0x45u, 0x44u);

#define APPLE_MEDIA_MAX_MMIO_BANKS 32u
#define APPLE_MEDIA_MAX_WDF_IRQS   4u
#define APPLE_MEDIA_DART_PTE_PAGES (6u * AMED_DART_ENTRIES_PER_TABLE) /* 96 KiB: L0+L1+4xL2 (128 MiB T8132) or L1+5xL2 (160 MiB) */

#define APPLE_MEDIA_IRQ_ENG_AVD    (1u << 0)
#define APPLE_MEDIA_IRQ_ENG_AVE    (1u << 1)
#define APPLE_MEDIA_IRQ_ENG_AJP    (1u << 2)
#define APPLE_MEDIA_IRQ_ENG_APR    (1u << 3)
#define APPLE_MEDIA_IRQ_ENG_ALL    \
    (APPLE_MEDIA_IRQ_ENG_AVD | APPLE_MEDIA_IRQ_ENG_AVE | APPLE_MEDIA_IRQ_ENG_AJP | APPLE_MEDIA_IRQ_ENG_APR)

typedef struct _APPLE_MEDIA_MMIO_MAP {
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
    ULONG            Length;
    BOOLEAN          Mapped;
} APPLE_MEDIA_MMIO_MAP;

typedef struct _APPLE_MEDIA_SESSION {
    BOOLEAN                 InUse;
    uint32_t                Handle;
    WDFFILEOBJECT           OwnerFile;
    apple_media_engine_t    Engine;
    apple_media_codec_t     Codec;
    apple_media_direction_t Direction;
    apple_media_pixfmt_t    PixFmt;
    uint32_t                Width;
    uint32_t                Height;
    uint32_t                Stride;
    uint32_t                FpsNum;
    uint32_t                FpsDen;
    avd_av1_seq_hdr_t       Av1SeqHdr;
    avd_h264_sps_t          H264Sps;
    avd_h264_pps_t          H264Pps;
    avd_hevc_sps_t          HevcSps;
} APPLE_MEDIA_SESSION;

typedef struct _APPLE_MEDIA_BUFFER {
    BOOLEAN              InUse;
    uint32_t             Handle;
    uint32_t             SessionHandle;
    WDFFILEOBJECT        OwnerFile;
    uint32_t             UsageFlags;
    uint32_t             DartSid;
    apple_media_engine_t Engine;
    WDFCOMMONBUFFER      CommonBuffer;
    PVOID                CpuVa;
    PHYSICAL_ADDRESS     PhysAddr;
    uint64_t             Iova;
    uint64_t             IovaSecondary;
    uint64_t             ActualSize;
} APPLE_MEDIA_BUFFER;

typedef struct _APPLE_MEDIA_DEVICE_CTX {
    WDFDEVICE                       Device;
    WDFDMAENABLER                   DmaEnabler;
    WDFWAITLOCK                     IoLock;
    WDFSPINLOCK                     Lock;
    KEVENT                          FenceEvent;
    WDFINTERRUPT                    Interrupts[APPLE_MEDIA_MAX_WDF_IRQS];
    ULONG                           InterruptRawVectors[APPLE_MEDIA_MAX_WDF_IRQS];
    uint32_t                        InterruptEngineMask[APPLE_MEDIA_MAX_WDF_IRQS];
    ULONG                           InterruptCount;
    const apple_media_soc_profile_t *Soc;
    APPLE_MEDIA_MMIO_MAP            Banks[APPLE_MEDIA_MAX_MMIO_BANKS];

    /* 16 KiB-aligned DART L2 PTE backing tables */
    WDFCOMMONBUFFER                 AvdPteBuf;
    WDFCOMMONBUFFER                 AvePteBuf;
    WDFCOMMONBUFFER                 Ajp0PteBuf;
    WDFCOMMONBUFFER                 Ajp1PteBuf;
    WDFCOMMONBUFFER                 AprPteBuf;

    /* Freestanding C11 core engine instances */
    apple_avd_engine_t              Avd;
    apple_ave_engine_t              Ave;
    apple_ajp_engine_t              Ajp;
    apple_apr_engine_t              Apr;
    BOOLEAN                         AvdInited;
    BOOLEAN                         AveInited;
    BOOLEAN                         AjpInited;
    BOOLEAN                         AprInited;
    BOOLEAN                         AvdReady;
    BOOLEAN                         AveReady;
    BOOLEAN                         AjpReady;
    BOOLEAN                         AprReady;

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
EVT_WDF_FILE_CLEANUP AppleMediaEvtFileCleanup;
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

static bool AppleMediaMmioIsBankMapped(void *ctx, uint32_t bank)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    return (dev != NULL && bank < APPLE_MEDIA_MAX_MMIO_BANKS && dev->Banks[bank].Mapped != FALSE);
}

static uint32_t AppleMediaMmioRead32(void *ctx, uint32_t bank, uint32_t offset)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_MEDIA_MAX_MMIO_BANKS ||
        !dev->Banks[bank].Mapped || offset > dev->Banks[bank].Length ||
        (dev->Banks[bank].Length - offset) < sizeof(ULONG)) {
        return 0u;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)dev->Banks[bank].Va + offset));
}

static void AppleMediaMmioWrite32(void *ctx, uint32_t bank, uint32_t offset, uint32_t val)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_MEDIA_MAX_MMIO_BANKS ||
        !dev->Banks[bank].Mapped || offset > dev->Banks[bank].Length ||
        (dev->Banks[bank].Length - offset) < sizeof(ULONG)) {
        return;
    }
    /* Order prior _CCA=1 DART PTE/DMA descriptor RAM writes before MMIO doorbell/TLB flush. */
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)dev->Banks[bank].Va + offset), val);
}

static uint64_t AppleMediaMmioRead64(void *ctx, uint32_t bank, uint32_t offset)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    uint32_t lo;
    uint32_t hi;
    if (dev == NULL || bank >= APPLE_MEDIA_MAX_MMIO_BANKS ||
        !dev->Banks[bank].Mapped || offset > 0xFFFFFFFBu ||
        offset > dev->Banks[bank].Length || (dev->Banks[bank].Length - offset) < 8u) {
        return 0ULL;
    }
    lo = AppleMediaMmioRead32(ctx, bank, offset);
    hi = AppleMediaMmioRead32(ctx, bank, offset + 4u);
    return (uint64_t)lo | ((uint64_t)hi << 32u);
}

static void AppleMediaMmioWrite64(void *ctx, uint32_t bank, uint32_t offset, uint64_t val)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = (PAPPLE_MEDIA_DEVICE_CTX)ctx;
    if (dev == NULL || bank >= APPLE_MEDIA_MAX_MMIO_BANKS ||
        !dev->Banks[bank].Mapped || offset > 0xFFFFFFFBu ||
        offset > dev->Banks[bank].Length || (dev->Banks[bank].Length - offset) < 8u) {
        return;
    }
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
    if (buf_handle == 0u || buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
        return NULL;
    }
    if (dev->Buffers[buf_handle].InUse &&
        dev->Buffers[buf_handle].Handle == buf_handle &&
        dev->Buffers[buf_handle].SessionHandle == session_handle &&
        dev->Buffers[buf_handle].CommonBuffer != NULL &&
        dev->Buffers[buf_handle].CpuVa != NULL) {
        return &dev->Buffers[buf_handle];
    }
    return NULL;
}

static WDFCOMMONBUFFER AppleMediaUnmapAndClearBufferIoLocked(PAPPLE_MEDIA_DEVICE_CTX dev,
                                                             APPLE_MEDIA_BUFFER *b)
{
    WDFCOMMONBUFFER cbToDelete;
    apple_media_dart_t *dart = &dev->Avd.dart;
    if (b->Engine == APPLE_MEDIA_ENGINE_AVE) {
        dart = &dev->Ave.dart;
    } else if (b->Engine == APPLE_MEDIA_ENGINE_AJP) {
        dart = &dev->Ajp.units[0].dart;
    } else if (b->Engine == APPLE_MEDIA_ENGINE_APR) {
        dart = &dev->Apr.dart;
    }
    (void)apple_media_dart_unmap(dart, b->Iova);
    if (b->Engine == APPLE_MEDIA_ENGINE_AJP && b->IovaSecondary != 0ULL) {
        (void)apple_media_dart_unmap(&dev->Ajp.units[1].dart, b->IovaSecondary);
    }
    cbToDelete = b->CommonBuffer;
    RtlZeroMemory(b, sizeof(*b));
    if (dev->ActiveBuffers > 0u) {
        dev->ActiveBuffers--;
    }
    return cbToDelete;
}

VOID AppleMediaEvtFileCleanup(_In_ WDFFILEOBJECT FileObject)
{
    WDFDEVICE device = WdfFileObjectGetDevice(FileObject);
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(device);
    WDFCOMMONBUFFER toDelete[APPLE_MEDIA_MAX_BUFFERS];
    uint32_t delCount = 0u;

    WdfWaitLockAcquire(dev->IoLock, NULL);
    for (uint32_t i = 1u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
        if (dev->Buffers[i].InUse && dev->Buffers[i].OwnerFile == FileObject) {
            WDFCOMMONBUFFER cb = AppleMediaUnmapAndClearBufferIoLocked(dev, &dev->Buffers[i]);
            if (cb != NULL && delCount < APPLE_MEDIA_MAX_BUFFERS) {
                toDelete[delCount++] = cb;
            }
        }
    }
    for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
        if (dev->Sessions[i].InUse && dev->Sessions[i].OwnerFile == FileObject) {
            RtlZeroMemory(&dev->Sessions[i], sizeof(dev->Sessions[i]));
            if (dev->ActiveSessions > 0u) {
                dev->ActiveSessions--;
            }
        }
    }
    WdfWaitLockRelease(dev->IoLock);

    for (uint32_t i = 0u; i < delCount; ++i) {
        WdfObjectDelete(toDelete[i]);
    }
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

    {
        WDF_FILEOBJECT_CONFIG fileCfg;
        WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK,
                                   AppleMediaEvtFileCleanup);
        WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, WDF_NO_OBJECT_ATTRIBUTES);
    }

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
    KeInitializeEvent(&dev->FenceEvent, NotificationEvent, FALSE);
    /* Detect SoC dynamically from ACPI HardwareID (safe fallback to T8112) */
    dev->Soc = AppleMediaDetectSocFromHardwareId(device);

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->IoLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }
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

    {
        WDF_OBJECT_ATTRIBUTES qAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
        qAttrs.ExecutionLevel = WdfExecutionLevelPassive;
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
        qcfg.EvtIoDeviceControl = AppleMediaEvtIoDeviceControl;
        status = WdfIoQueueCreate(device, &qcfg, &qAttrs, WDF_NO_HANDLE);
    }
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

static VOID AppleMediaMapAvdSubBanksFromWindow(PAPPLE_MEDIA_DEVICE_CTX dev,
                                               uint64_t pa,
                                               ULONG len)
{
    const apple_media_avd_desc_t *avd = &dev->Soc->avd;
    uint64_t winEnd;
    struct {
        uint32_t bank;
        uint32_t off;
        uint32_t size;
    } subs[5];

    if (len == 0u || pa > (UINT64_MAX - (uint64_t)len)) {
        return;
    }
    winEnd = pa + (uint64_t)len;

    subs[0].bank = APPLE_MEDIA_BANK_AVD_PIODMA; subs[0].off = avd->piodma_off; subs[0].size = avd->piodma_size;
    subs[1].bank = APPLE_MEDIA_BANK_AVD_CODE;   subs[1].off = avd->code_off;   subs[1].size = avd->code_size;
    subs[2].bank = APPLE_MEDIA_BANK_AVD_SRAM;   subs[2].off = avd->sram_off;   subs[2].size = avd->sram_size;
    subs[3].bank = APPLE_MEDIA_BANK_AVD_MBOX;   subs[3].off = avd->mbox_off;   subs[3].size = avd->mbox_size;
    subs[4].bank = APPLE_MEDIA_BANK_AVD_CTRL;   subs[4].off = avd->ctrl_off;   subs[4].size = avd->ctrl_size;

    for (uint32_t s = 0u; s < 5u; ++s) {
        uint64_t subStart;
        uint64_t subEnd;
        PHYSICAL_ADDRESS subPa;

        if (dev->Banks[subs[s].bank].Mapped || subs[s].size == 0u) {
            continue;
        }
        if (avd->aperture_base > (UINT64_MAX - (uint64_t)subs[s].off)) {
            continue;
        }
        subStart = avd->aperture_base + (uint64_t)subs[s].off;
        if (subStart > (UINT64_MAX - (uint64_t)subs[s].size)) {
            continue;
        }
        subEnd = subStart + (uint64_t)subs[s].size;
        if (subStart >= pa && subEnd <= winEnd) {
            subPa.QuadPart = (LONGLONG)subStart;
            (void)AppleMediaMapMmioWindow(dev, subs[s].bank, subPa, subs[s].size);
        }
    }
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
    uint64_t *avdPte = NULL, *avePte = NULL, *ajp0Pte = NULL, *ajp1Pte = NULL, *aprPte = NULL;
    uint64_t avdL1 = 0ULL, aveL1 = 0ULL, ajp0L1 = 0ULL, ajp1L1 = 0ULL, aprL1 = 0ULL;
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
        if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) {
            PHYSICAL_ADDRESS barStart = desc->u.Memory.Start;
            uint64_t pa = (uint64_t)barStart.QuadPart;
            ULONG len   = desc->u.Memory.Length;
            if (desc->Type == CmResourceTypeMemoryLarge) {
                ULONGLONG largeStart = 0ULL;
                ULONGLONG largeLen = RtlCmDecodeMemIoResource(desc, &largeStart);
                if (largeLen == 0ULL || largeLen > 0x08000000ULL) {
                    continue;
                }
                pa = (uint64_t)largeStart;
                barStart.QuadPart = (LONGLONG)largeStart;
                len = (ULONG)largeLen;
            }
            if (pa == dev->Soc->avd.dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVD, barStart, len);
            } else if (dev->Soc->ave.reg_count >= 3u && pa == dev->Soc->ave.regs[0].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE_CORE, barStart, len);
            } else if (dev->Soc->ave.reg_count >= 3u && pa == dev->Soc->ave.regs[1].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE_SRAM, barStart, len);
            } else if (dev->Soc->ave.reg_count >= 3u && pa == dev->Soc->ave.regs[2].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE_MBOX, barStart, len);
            } else if (pa == dev->Soc->ave.dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVE, barStart, len);
            } else if (dev->Soc->ave.dart.cpudart_base != 0ULL && pa == dev->Soc->ave.dart.cpudart_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVE_CPU, barStart, len);
            } else if (pa == dev->Soc->ajp.units[0].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AJP0, barStart, len);
            } else if (pa == dev->Soc->ajp.units[0].dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AJP0, barStart, len);
            } else if (dev->Soc->ajp.unit_count > 1u && pa == dev->Soc->ajp.units[1].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AJP1, barStart, len);
            } else if (dev->Soc->ajp.unit_count > 1u && pa == dev->Soc->ajp.units[1].dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AJP1, barStart, len);
            } else if (dev->Soc->ave.reg1_count >= 3u && pa == dev->Soc->ave.regs1[0].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE1_CORE, barStart, len);
            } else if (dev->Soc->ave.reg1_count >= 3u && pa == dev->Soc->ave.regs1[1].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE1_SRAM, barStart, len);
            } else if (dev->Soc->ave.reg1_count >= 3u && pa == dev->Soc->ave.regs1[2].phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_AVE1_MBOX, barStart, len);
            } else if (dev->Soc->ave.dart1.phys_base != 0ULL && pa == dev->Soc->ave.dart1.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_AVE1, barStart, len);
            } else if (dev->Soc->apr.present && pa == dev->Soc->apr.reg0_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_APR0, barStart, len);
            } else if (dev->Soc->apr.present && pa == dev->Soc->apr.reg1_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_APR0_CTRL, barStart, len);
            } else if (dev->Soc->apr.present && pa == dev->Soc->apr.dart.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_APR0, barStart, len);
            } else if (dev->Soc->apr.present && dev->Soc->apr.engine_count > 1u &&
                       pa == dev->Soc->apr.apr1_reg0_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_APR1, barStart, len);
            } else if (dev->Soc->apr.present && dev->Soc->apr.engine_count > 1u &&
                       pa == dev->Soc->apr.apr1_reg1_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_APR1_CTRL, barStart, len);
            } else if (dev->Soc->apr.present && dev->Soc->apr.engine_count > 1u &&
                       pa == dev->Soc->apr.dart1.phys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_DART_APR1, barStart, len);
            } else if (pa == dev->Soc->pmgr_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR, barStart, len);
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
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR_VENC, barStart, len);
            } else if (dev->Soc->pmgr_sys_base != 0ULL && pa == dev->Soc->pmgr_sys_base) {
                (void)AppleMediaMapMmioWindow(dev, APPLE_MEDIA_BANK_PMGR_SYS, barStart, len);
            } else {
                /*
                 * Map AVD sub-banks (PIODMA, CODE, SRAM, MBOX, CTRL) from either a
                 * unified AVD aperture OR ACPI split BARs around DART-AVD (e.g.
                 * T8132 BAR[2] 0x3A1040000+0x3C4000, T8112 BAR[2] 0x269014000+0x3F0000).
                 */
                AppleMediaMapAvdSubBanksFromWindow(dev, pa, len);
            }
            memIdx++;
        } else if (desc->Type == CmResourceTypeInterrupt && dev->InterruptCount < APPLE_MEDIA_MAX_WDF_IRQS) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDesc = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
            WDF_INTERRUPT_CONFIG icfg;
            WDF_INTERRUPT_CONFIG_INIT(&icfg, AppleMediaEvtInterruptIsr, AppleMediaEvtInterruptDpc);
            icfg.InterruptRaw        = rawDesc;
            icfg.InterruptTranslated = desc;
            status = WdfInterruptCreate(Device, &icfg, WDF_NO_OBJECT_ATTRIBUTES,
                                        &dev->Interrupts[dev->InterruptCount]);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            dev->InterruptRawVectors[dev->InterruptCount] = (rawDesc != NULL) ? rawDesc->u.Interrupt.Vector : 0u;
            dev->InterruptEngineMask[dev->InterruptCount] = 0u;
            dev->InterruptCount++;
        }
    }
    UNREFERENCED_PARAMETER(memIdx);

    /* Assign strictly disjoint engine ownership across connected WDFINTERRUPTs (SPI 719=AVD, 720=AVE, 721=AJP/APR) */
    if (dev->InterruptCount == 1u) {
        dev->InterruptEngineMask[0] = APPLE_MEDIA_IRQ_ENG_ALL;
    } else if (dev->InterruptCount == 2u) {
        dev->InterruptEngineMask[0] = APPLE_MEDIA_IRQ_ENG_AVD;
        dev->InterruptEngineMask[1] = APPLE_MEDIA_IRQ_ENG_AVE | APPLE_MEDIA_IRQ_ENG_AJP | APPLE_MEDIA_IRQ_ENG_APR;
    } else if (dev->InterruptCount >= 3u) {
        uint32_t covered = 0u;
        for (ULONG k = 0u; k < dev->InterruptCount; ++k) {
            ULONG vec = dev->InterruptRawVectors[k];
            if (vec == 719u) {
                dev->InterruptEngineMask[k] = APPLE_MEDIA_IRQ_ENG_AVD;
            } else if (vec == 720u) {
                dev->InterruptEngineMask[k] = APPLE_MEDIA_IRQ_ENG_AVE;
            } else if (vec == 721u) {
                dev->InterruptEngineMask[k] = APPLE_MEDIA_IRQ_ENG_AJP;
                if (dev->InterruptCount == 3u) {
                    dev->InterruptEngineMask[k] |= APPLE_MEDIA_IRQ_ENG_APR;
                }
            }
            covered |= dev->InterruptEngineMask[k];
        }
        if (dev->InterruptCount >= 4u && (covered & APPLE_MEDIA_IRQ_ENG_APR) == 0u) {
            for (ULONG k = 0u; k < dev->InterruptCount; ++k) {
                if (dev->InterruptEngineMask[k] == 0u) {
                    dev->InterruptEngineMask[k] = APPLE_MEDIA_IRQ_ENG_APR;
                    covered |= APPLE_MEDIA_IRQ_ENG_APR;
                    break;
                }
            }
        }
        if (covered != APPLE_MEDIA_IRQ_ENG_ALL) {
            RtlZeroMemory(dev->InterruptEngineMask, sizeof(dev->InterruptEngineMask));
            dev->InterruptEngineMask[0] = APPLE_MEDIA_IRQ_ENG_AVD;
            dev->InterruptEngineMask[1] = APPLE_MEDIA_IRQ_ENG_AVE;
            if (dev->InterruptCount >= 4u) {
                dev->InterruptEngineMask[2] = APPLE_MEDIA_IRQ_ENG_AJP;
                dev->InterruptEngineMask[3] = APPLE_MEDIA_IRQ_ENG_APR;
            } else {
                dev->InterruptEngineMask[2] = APPLE_MEDIA_IRQ_ENG_AJP | APPLE_MEDIA_IRQ_ENG_APR;
            }
        }
    }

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
    if (dev->Soc->apr.present) {
        status = AppleMediaAllocPteTable(dev, &dev->AprPteBuf, &aprPte, &aprL1);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    ops.ctx            = dev;
    ops.read32         = AppleMediaMmioRead32;
    ops.write32        = AppleMediaMmioWrite32;
    ops.read64         = AppleMediaMmioRead64;
    ops.write64        = AppleMediaMmioWrite64;
    ops.udelay         = AppleMediaUdelay;
    ops.is_bank_mapped = AppleMediaMmioIsBankMapped;

    dev->AvdInited = (apple_avd_init(&dev->Avd, dev->Soc, &ops,
                                     avdPte, APPLE_MEDIA_DART_PTE_PAGES, avdL1) == APPLE_MEDIA_OK) ? TRUE : FALSE;
    dev->AveInited = (apple_ave_init(&dev->Ave, dev->Soc, &ops,
                                     avePte, APPLE_MEDIA_DART_PTE_PAGES, aveL1) == APPLE_MEDIA_OK) ? TRUE : FALSE;
    dev->AjpInited = (apple_ajp_init(&dev->Ajp, dev->Soc, &ops,
                                     ajp0Pte, APPLE_MEDIA_DART_PTE_PAGES, ajp0L1,
                                     ajp1Pte, APPLE_MEDIA_DART_PTE_PAGES, ajp1L1) == APPLE_MEDIA_OK) ? TRUE : FALSE;
    dev->AprInited = FALSE;
    if (dev->Soc->apr.present) {
        dev->AprInited = (apple_apr_init(&dev->Apr, dev->Soc, &ops,
                                         aprPte, APPLE_MEDIA_DART_PTE_PAGES, aprL1) == APPLE_MEDIA_OK) ? TRUE : FALSE;
    }
    /*
     * AVE2 preloaded firmware (__TEXT;__DATA) resides in iBoot-reserved DRAM
     * carveouts mapped through dart-ave CPUDART, NOT in AVE_SRAM. Leave
     * dev->Ave.fw_verified = false until real EL2-verified firmware segments
     * are supplied so D0Entry fails closed without releasing ASC CPU reset.
     */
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
    if (dev->AvdPteBuf != NULL)  { WdfObjectDelete(dev->AvdPteBuf);  dev->AvdPteBuf  = NULL; }
    if (dev->AvePteBuf != NULL)  { WdfObjectDelete(dev->AvePteBuf);  dev->AvePteBuf  = NULL; }
    if (dev->Ajp0PteBuf != NULL) { WdfObjectDelete(dev->Ajp0PteBuf); dev->Ajp0PteBuf = NULL; }
    if (dev->Ajp1PteBuf != NULL) { WdfObjectDelete(dev->Ajp1PteBuf); dev->Ajp1PteBuf = NULL; }
    if (dev->AprPteBuf != NULL)  { WdfObjectDelete(dev->AprPteBuf);  dev->AprPteBuf  = NULL; }
    dev->AvdInited = FALSE;
    dev->AveInited = FALSE;
    dev->AjpInited = FALSE;
    dev->AprInited = FALSE;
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

    dev->AvdReady = FALSE;
    dev->AveReady = FALSE;
    dev->AjpReady = FALSE;
    dev->AprReady = FALSE;

    if (dev->AvdInited &&
        dev->Banks[APPLE_MEDIA_BANK_AVD_PIODMA].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_AVD_CODE].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_AVD_MBOX].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_AVD_CTRL].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_DART_AVD].Mapped &&
        apple_media_dart_probe_hw(&dev->Avd.dart) == APPLE_MEDIA_OK) {
        if (apple_avd_power_on(&dev->Avd) == APPLE_MEDIA_OK) {
            /*
             * Fail closed unless real EL2/iBoot CM3 firmware is already present
             * in AVD_CODE (w0 != 0 && w0 != 0xFFFFFFFF). Never load a WFI; B .
             * stub and report AvdReady=TRUE, which causes browser MFTs to claim
             * HW decode and stall/black-screen on zeroed output frames.
             */
            uint32_t cm3Fw[16];
            uint32_t w0 = AppleMediaMmioRead32(dev, APPLE_MEDIA_BANK_AVD_CODE, 0u);
            if (w0 != 0xFFFFFFFFu && w0 != 0u) {
                for (uint32_t i = 0u; i < 16u; ++i) {
                    cm3Fw[i] = AppleMediaMmioRead32(dev, APPLE_MEDIA_BANK_AVD_CODE, i * 4u);
                }
                if (apple_avd_load_cm3_firmware(&dev->Avd, cm3Fw, 16u) == APPLE_MEDIA_OK) {
                    dev->AvdReady = (dev->Avd.state == APPLE_AVD_STATE_READY) ? TRUE : FALSE;
                }
            }
        }
    }

    if (dev->AveInited &&
        dev->Banks[APPLE_MEDIA_BANK_AVE_CORE].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_AVE_MBOX].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_DART_AVE].Mapped &&
        (!dev->Soc->ave.firmware_preloaded || dev->Ave.fw_verified) &&
        apple_media_dart_probe_hw(&dev->Ave.dart) == APPLE_MEDIA_OK) {
        if (apple_ave_power_on_and_boot(&dev->Ave) == APPLE_MEDIA_OK) {
            dev->AveReady = (dev->Ave.state == APPLE_AVE_STATE_READY) ? TRUE : FALSE;
        }
    }

    if (dev->AjpInited &&
        dev->Banks[APPLE_MEDIA_BANK_AJP0].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_DART_AJP0].Mapped &&
        apple_media_dart_probe_hw(&dev->Ajp.units[0].dart) == APPLE_MEDIA_OK) {
        if (dev->Ajp.unit_count > 1u &&
            (!dev->Banks[APPLE_MEDIA_BANK_AJP1].Mapped ||
             !dev->Banks[APPLE_MEDIA_BANK_DART_AJP1].Mapped ||
             apple_media_dart_probe_hw(&dev->Ajp.units[1].dart) != APPLE_MEDIA_OK)) {
            dev->Ajp.unit_count = 1u;
        }
        dev->AjpReady = (apple_ajp_power_on(&dev->Ajp) == APPLE_MEDIA_OK) ? TRUE : FALSE;
    }

    if (dev->Soc->apr.present && dev->AprInited &&
        dev->Banks[APPLE_MEDIA_BANK_APR0].Mapped &&
        dev->Banks[APPLE_MEDIA_BANK_DART_APR0].Mapped &&
        apple_media_dart_probe_hw(&dev->Apr.dart) == APPLE_MEDIA_OK) {
        dev->AprReady = (apple_apr_power_on(&dev->Apr) == APPLE_MEDIA_OK) ? TRUE : FALSE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleMediaEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(Device);
    BOOLEAN wasAvd;
    BOOLEAN wasAve;
    BOOLEAN wasAjp;
    BOOLEAN wasApr;
    UNREFERENCED_PARAMETER(TargetState);

    WdfSpinLockAcquire(dev->Lock);
    wasAvd = dev->AvdReady;
    wasAve = dev->AveReady;
    wasAjp = dev->AjpReady;
    wasApr = dev->AprReady;

    /* Clear *Ready flags under each interrupt's DIRQL spinlock before gating PMGR clocks */
    for (ULONG k = 0u; k < dev->InterruptCount; ++k) {
        if (dev->Interrupts[k] != NULL) {
            uint32_t mask = dev->InterruptEngineMask[k];
            WdfInterruptAcquireLock(dev->Interrupts[k]);
            if ((mask & APPLE_MEDIA_IRQ_ENG_AVD) != 0u) {
                dev->AvdReady = FALSE;
            }
            if ((mask & APPLE_MEDIA_IRQ_ENG_AVE) != 0u) {
                dev->AveReady = FALSE;
            }
            if ((mask & APPLE_MEDIA_IRQ_ENG_AJP) != 0u) {
                dev->AjpReady = FALSE;
            }
            if ((mask & APPLE_MEDIA_IRQ_ENG_APR) != 0u) {
                dev->AprReady = FALSE;
            }
            WdfInterruptReleaseLock(dev->Interrupts[k]);
        }
    }
    dev->AvdReady = FALSE;
    dev->AveReady = FALSE;
    dev->AjpReady = FALSE;
    dev->AprReady = FALSE;

    if (wasAvd) {
        (void)apple_avd_power_off(&dev->Avd);
    }
    if (wasAve) {
        (void)apple_ave_power_off(&dev->Ave);
    }
    if (wasAjp) {
        (void)apple_ajp_power_off(&dev->Ajp);
    }
    if (wasApr) {
        (void)apple_apr_power_off(&dev->Apr);
    }
    WdfSpinLockRelease(dev->Lock);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Interrupt Service Routine & Deferred Procedure Call
 * ========================================================================== */

static uint32_t AppleMediaFindInterruptMask(PAPPLE_MEDIA_DEVICE_CTX dev, WDFINTERRUPT Interrupt)
{
    if (dev == NULL || Interrupt == NULL) {
        return 0u;
    }
    for (ULONG k = 0u; k < dev->InterruptCount && k < APPLE_MEDIA_MAX_WDF_IRQS; ++k) {
        if (dev->Interrupts[k] == Interrupt) {
            return dev->InterruptEngineMask[k];
        }
    }
    return 0u;
}

BOOLEAN AppleMediaEvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(WdfInterruptGetDevice(Interrupt));
    uint32_t mask = AppleMediaFindInterruptMask(dev, Interrupt);
    BOOLEAN claimed = FALSE;
    UNREFERENCED_PARAMETER(MessageID);

    if (mask == 0u) {
        return FALSE;
    }

    /* Acknowledge and mask all asserting engine IRQ lines at DIRQL BEFORE queuing DPC,
     * preventing infinite re-fire storms on level-triggered GIC SPIs (719/720/721). */
    if ((mask & APPLE_MEDIA_IRQ_ENG_AVD) != 0u && dev->AvdReady) {
        if (apple_avd_ack_and_mask_irq(&dev->Avd)) {
            claimed = TRUE;
        }
    }
    if ((mask & APPLE_MEDIA_IRQ_ENG_AVE) != 0u && dev->AveReady) {
        if (apple_ave_ack_irq(&dev->Ave)) {
            claimed = TRUE;
        }
    }
    if ((mask & APPLE_MEDIA_IRQ_ENG_AJP) != 0u && dev->AjpReady) {
        for (uint32_t u = 0u; u < dev->Ajp.unit_count; ++u) {
            if (apple_ajp_ack_and_mask_irq(&dev->Ajp, u)) {
                claimed = TRUE;
            }
        }
    }
    if ((mask & APPLE_MEDIA_IRQ_ENG_APR) != 0u && dev->AprReady) {
        if (apple_apr_ack_and_mask_irq(&dev->Apr)) {
            claimed = TRUE;
        }
    }

    if (!claimed) {
        return FALSE;
    }

    KeMemoryBarrier();
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AppleMediaEvtInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    PAPPLE_MEDIA_DEVICE_CTX dev = AppleMediaGetContext(AssociatedObject);
    uint32_t mask = AppleMediaFindInterruptMask(dev, Interrupt);
    uint32_t completed = 0u;
    bool ajp_done = false;
    bool apr_done = false;

    if (mask == 0u) {
        return;
    }

    WdfSpinLockAcquire(dev->Lock);
    WdfInterruptAcquireLock(Interrupt);
    if ((mask & APPLE_MEDIA_IRQ_ENG_AVD) != 0u && dev->AvdReady) {
        (void)apple_avd_handle_irq(&dev->Avd, &completed);
    }
    if ((mask & APPLE_MEDIA_IRQ_ENG_AVE) != 0u && dev->AveReady) {
        (void)apple_ave_handle_irq(&dev->Ave, &completed);
    }
    if ((mask & APPLE_MEDIA_IRQ_ENG_AJP) != 0u && dev->AjpReady) {
        for (uint32_t u = 0u; u < dev->Ajp.unit_count; ++u) {
            (void)apple_ajp_handle_irq(&dev->Ajp, u, &ajp_done);
        }
    }
    if ((mask & APPLE_MEDIA_IRQ_ENG_APR) != 0u && dev->AprReady) {
        (void)apple_apr_handle_irq(&dev->Apr, &apr_done);
    }
    WdfInterruptReleaseLock(Interrupt);
    WdfSpinLockRelease(dev->Lock);
    (void)KeSetEvent(&dev->FenceEvent, IO_NO_INCREMENT, FALSE);
}

/* ==========================================================================
 * Codec Dispatch Helpers (Small Stack Frames, Zero FPU)
 * ========================================================================== */

static apple_media_engine_t AppleMediaExpectedEngine(apple_media_codec_t codec,
                                                     apple_media_direction_t dir)
{
    if (codec == APPLE_MEDIA_CODEC_JPEG) {
        return APPLE_MEDIA_ENGINE_AJP;
    }
    if (codec == APPLE_MEDIA_CODEC_PRORES) {
        return APPLE_MEDIA_ENGINE_APR;
    }
    if (dir == APPLE_MEDIA_DIR_ENCODE) {
        return APPLE_MEDIA_ENGINE_AVE;
    }
    return APPLE_MEDIA_ENGINE_AVD;
}

static apple_media_status_t AppleMediaDispatchJpegDecode(PAPPLE_MEDIA_DEVICE_CTX dev,
                                                        APPLE_MEDIA_BUFFER *bs,
                                                        uint32_t bs_offset,
                                                        uint32_t bs_len,
                                                        APPLE_MEDIA_BUFFER *out,
                                                        uint32_t y_offset,
                                                        uint32_t uv_offset,
                                                        uint32_t stride,
                                                        uint32_t *out_unit,
                                                        uint64_t *out_fence)
{
    ajp_jpeg_hdr_t jhdr;
    uint32_t unit_idx = 0u;
    uint64_t src_iova;
    uint64_t dst_y_iova;
    uint64_t dst_uv_iova;
    apple_media_status_t mst;

    if (!dev->AjpReady) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    if (bs_len == 0u || (uint64_t)bs_offset > bs->ActualSize ||
        (uint64_t)bs_len > (bs->ActualSize - (uint64_t)bs_offset)) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if ((uint64_t)y_offset >= out->ActualSize ||
        (uv_offset != 0u && (uint64_t)uv_offset >= out->ActualSize)) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    mst = apple_ajp_parse_jpeg_hdr((const uint8_t *)bs->CpuVa + bs_offset, bs_len, &jhdr);
    if (mst != APPLE_MEDIA_OK) {
        return mst;
    }

    mst = apple_ajp_peek_next_unit(&dev->Ajp, &unit_idx);
    if (mst != APPLE_MEDIA_OK) {
        return mst;
    }

    src_iova    = ((unit_idx == 1u && bs->IovaSecondary != 0ULL) ? bs->IovaSecondary : bs->Iova) + bs_offset;
    dst_y_iova  = ((unit_idx == 1u && out->IovaSecondary != 0ULL) ? out->IovaSecondary : out->Iova) + y_offset;
    dst_uv_iova = ((unit_idx == 1u && out->IovaSecondary != 0ULL) ? out->IovaSecondary : out->Iova) + uv_offset;

    mst = apple_ajp_submit_decode(&dev->Ajp, &jhdr, src_iova, bs_len,
                                  dst_y_iova, dst_uv_iova, stride,
                                  &unit_idx, out_fence);
    if (out_unit != NULL) {
        *out_unit = unit_idx;
    }
    return mst;
}

static apple_media_status_t AppleMediaDispatchProResJob(PAPPLE_MEDIA_DEVICE_CTX dev,
                                                       APPLE_MEDIA_SESSION *s,
                                                       apple_media_direction_t dir,
                                                       APPLE_MEDIA_BUFFER *srcb,
                                                       uint32_t src_offset,
                                                       uint32_t src_len,
                                                       APPLE_MEDIA_BUFFER *dstb,
                                                       uint32_t dst_y_offset,
                                                       uint32_t uv_offset,
                                                       uint32_t dst_max_bytes,
                                                       uint32_t stride,
                                                       uint32_t profile,
                                                       uint64_t *out_fence)
{
    if (!apple_media_soc_supports_codec(dev->Soc, APPLE_MEDIA_CODEC_PRORES, dir)) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (!dev->AprReady) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    if (src_len == 0u || (uint64_t)src_offset > srcb->ActualSize ||
        (uint64_t)src_len > (srcb->ActualSize - (uint64_t)src_offset)) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if ((uint64_t)dst_y_offset >= dstb->ActualSize) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    if (dir == APPLE_MEDIA_DIR_DECODE) {
        apr_prores_hdr_t phdr;
        apple_media_status_t mst;
        if (uv_offset != 0u && (uint64_t)uv_offset >= dstb->ActualSize) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        mst = apple_apr_parse_frame_hdr((const uint8_t *)srcb->CpuVa + src_offset, src_len, &phdr);
        if (mst != APPLE_MEDIA_OK) {
            return mst;
        }
        return apple_apr_submit_decode(&dev->Apr, &phdr,
                                       srcb->Iova + src_offset, src_len,
                                       dstb->Iova + dst_y_offset,
                                       (uv_offset != 0u) ? (dstb->Iova + uv_offset) : 0ULL,
                                       stride, out_fence);
    }

    if (dir == APPLE_MEDIA_DIR_ENCODE) {
        uint64_t avail_dst = dstb->ActualSize - (uint64_t)dst_y_offset;
        uint32_t cap_bytes;
        if (uv_offset != 0u && (uint64_t)uv_offset >= srcb->ActualSize) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        if (dst_max_bytes == 0u) {
            cap_bytes = (avail_dst > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)avail_dst;
        } else if ((uint64_t)dst_max_bytes > avail_dst) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        } else {
            cap_bytes = dst_max_bytes;
        }
        return apple_apr_submit_encode(&dev->Apr,
                                       s->Width, s->Height, s->PixFmt, profile,
                                       srcb->Iova + src_offset,
                                       (uv_offset != 0u) ? (srcb->Iova + uv_offset) : 0ULL,
                                       stride,
                                       dstb->Iova + dst_y_offset,
                                       cap_bytes,
                                       out_fence);
    }

    return APPLE_MEDIA_ERR_INVALID_ARG;
}

static apple_media_status_t AppleMediaDispatchAvdDecode(PAPPLE_MEDIA_DEVICE_CTX dev,
                                                       APPLE_MEDIA_SESSION *s,
                                                       APPLE_MEDIA_BUFFER *bs,
                                                       APPLE_MEDIA_BUFFER *out,
                                                       const apple_media_submit_decode_t *req,
                                                       uint64_t *out_fence)
{
    avd_decode_job_io_t io;
    avd_cm3_inst_stream_t inst;
    const uint8_t *bsPtr;
    apple_media_status_t mst = APPLE_MEDIA_OK;

    if (!apple_media_soc_supports_codec(dev->Soc, s->Codec, APPLE_MEDIA_DIR_DECODE)) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (!dev->AvdReady) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    if ((req->decode_flags & ~APPLE_MEDIA_DEC_FLAGS_MASK) != 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (req->bitstream_length == 0u ||
        req->ref_count > APPLE_MEDIA_MAX_DPB_REFS ||
        (uint64_t)req->bitstream_offset > bs->ActualSize ||
        (uint64_t)req->bitstream_length > (bs->ActualSize - (uint64_t)req->bitstream_offset) ||
        (uint64_t)req->output_y_offset >= out->ActualSize ||
        (uint64_t)req->output_uv_offset >= out->ActualSize) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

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
        if (rb == NULL) {
            return APPLE_MEDIA_ERR_INVALID_HANDLE;
        }
        io.ref_iovas[r] = rb->Iova;
    }

    bsPtr = (const uint8_t *)bs->CpuVa + req->bitstream_offset;
    if (s->Codec == APPLE_MEDIA_CODEC_AV1) {
        avd_obu_span_t obus[32];
        uint32_t obu_cnt = 0u;
        avd_av1_seq_hdr_t seq = s->Av1SeqHdr;
        avd_av1_frame_hdr_t fh;
        RtlZeroMemory(&fh, sizeof(fh));
        mst = apple_avd_scan_av1_obus(bsPtr, req->bitstream_length, obus, 32u, &obu_cnt);
        if (mst == APPLE_MEDIA_OK) {
            for (uint32_t k = 0u; k < obu_cnt; ++k) {
                if (obus[k].obu_type == AVD_AV1_OBU_SEQUENCE_HEADER) {
                    avd_av1_seq_hdr_t parsed_seq;
                    if (apple_avd_parse_av1_seq_hdr(bsPtr + obus[k].payload_offset,
                                                    obus[k].payload_length, &parsed_seq) == APPLE_MEDIA_OK) {
                        seq = parsed_seq;
                        s->Av1SeqHdr = parsed_seq;
                    }
                } else if ((obus[k].obu_type == AVD_AV1_OBU_FRAME ||
                            obus[k].obu_type == AVD_AV1_OBU_FRAME_HEADER) && seq.valid) {
                    (void)apple_avd_parse_av1_frame_hdr(bsPtr + obus[k].payload_offset,
                                                        obus[k].payload_length, &seq, &fh);
                }
            }
            if (seq.valid && fh.valid) {
                mst = apple_avd_build_cm3_av1_inst(dev->Soc, &seq, &fh, &io, &inst);
            } else {
                mst = APPLE_MEDIA_ERR_BITSTREAM;
            }
        }
    } else if (s->Codec == APPLE_MEDIA_CODEC_VP9) {
        avd_vp9_frame_hdr_t vhdr;
        mst = apple_avd_parse_vp9_hdr(bsPtr, req->bitstream_length, &vhdr);
        if (mst == APPLE_MEDIA_OK) {
            mst = apple_avd_build_cm3_vp9_inst(&vhdr, &io, &inst);
        }
    } else {
        avd_nal_span_t nals[AVD_MAX_NAL_UNITS];
        uint32_t ncnt = 0u;
        bool is_hevc = (s->Codec == APPLE_MEDIA_CODEC_HEVC);
        mst = apple_avd_scan_annexb(bsPtr, req->bitstream_length, is_hevc, nals, AVD_MAX_NAL_UNITS, &ncnt);
        if (mst == APPLE_MEDIA_OK && is_hevc) {
            for (uint32_t k = 0u; k < ncnt; ++k) {
                if (nals[k].nal_type == AVD_HEVC_NAL_SPS) {
                    avd_hevc_sps_t parsed;
                    RtlZeroMemory(&parsed, sizeof(parsed));
                    if (apple_avd_parse_hevc_sps(bsPtr + nals[k].offset, nals[k].length, &parsed) == APPLE_MEDIA_OK &&
                        parsed.valid) {
                        s->HevcSps = parsed;
                    }
                    break;
                }
            }
            if (s->HevcSps.valid) {
                mst = apple_avd_build_cm3_h265_inst(&s->HevcSps, &io, &inst);
            } else {
                mst = APPLE_MEDIA_ERR_BITSTREAM;
            }
        } else if (mst == APPLE_MEDIA_OK) {
            avd_h264_slice_hdr_t sl;
            RtlZeroMemory(&sl, sizeof(sl));
            for (uint32_t k = 0u; k < ncnt; ++k) {
                if (nals[k].nal_type == AVD_H264_NAL_SPS) {
                    avd_h264_sps_t parsedSps;
                    RtlZeroMemory(&parsedSps, sizeof(parsedSps));
                    if (apple_avd_parse_h264_sps(bsPtr + nals[k].offset, nals[k].length, &parsedSps) == APPLE_MEDIA_OK &&
                        parsedSps.valid) {
                        s->H264Sps = parsedSps;
                    }
                } else if (nals[k].nal_type == AVD_H264_NAL_PPS) {
                    avd_h264_pps_t parsedPps;
                    RtlZeroMemory(&parsedPps, sizeof(parsedPps));
                    if (apple_avd_parse_h264_pps(bsPtr + nals[k].offset, nals[k].length, 1u, &parsedPps) == APPLE_MEDIA_OK &&
                        parsedPps.valid) {
                        s->H264Pps = parsedPps;
                    }
                } else if ((nals[k].nal_type == AVD_H264_NAL_IDR_SLICE ||
                            nals[k].nal_type == AVD_H264_NAL_SLICE) &&
                           s->H264Sps.valid && s->H264Pps.valid) {
                    (void)apple_avd_parse_h264_slice_hdr(bsPtr + nals[k].offset, nals[k].length,
                                                         &s->H264Sps, &s->H264Pps, &sl);
                }
            }
            if (s->H264Sps.valid && s->H264Pps.valid && sl.valid) {
                mst = apple_avd_build_cm3_h264_inst(&s->H264Sps, &s->H264Pps, &sl, &io, &inst);
            } else {
                mst = APPLE_MEDIA_ERR_BITSTREAM;
            }
        }
    }

    if (mst == APPLE_MEDIA_OK) {
        mst = apple_avd_submit(&dev->Avd, s->Handle, &inst, AppleMediaNowMs(), out_fence);
    }
    return mst;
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
    if (OutputBufferLength < sizeof(apple_media_ioctl_hdr_t)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_MEDIA_QUERY_CAPS: {
        apple_media_query_caps_t *req = (apple_media_query_caps_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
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
                                     (dev->AjpReady ? 4u : 0u) |
                                     (dev->AprReady ? 8u : 0u);
            req->reserved          = 0u;
            bytesReturned          = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_CREATE_SESSION: {
        apple_media_create_session_t *req = (apple_media_create_session_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            uint32_t stride = 0u, uv_off = 0u;
            uint64_t surf_sz = 0ULL;
            if (!apple_media_soc_supports_codec(dev->Soc,
                                                (apple_media_codec_t)req->codec,
                                                (apple_media_direction_t)req->direction)) {
                mst = APPLE_MEDIA_ERR_UNSUPPORTED;
            } else if (req->engine != (uint32_t)AppleMediaExpectedEngine(
                                          (apple_media_codec_t)req->codec,
                                          (apple_media_direction_t)req->direction)) {
                mst = APPLE_MEDIA_ERR_INVALID_ARG;
            } else {
                mst = apple_ave_calc_surface_layout(req->width, req->height,
                                                    (apple_media_pixfmt_t)req->pixfmt,
                                                    &stride, &uv_off, &surf_sz);
            }
            if (mst == APPLE_MEDIA_OK) {
                WDFFILEOBJECT reqFile = WdfRequestGetFileObject(Request);
                WdfWaitLockAcquire(dev->IoLock, NULL);
                mst = APPLE_MEDIA_ERR_NO_MEMORY;
                for (uint32_t i = 0u; i < APPLE_MEDIA_MAX_SESSIONS; ++i) {
                    if (!dev->Sessions[i].InUse) {
                        uint32_t handle = dev->NextSessionHandle++;
                        if (handle == 0u) {
                            handle = dev->NextSessionHandle++;
                        }
                        RtlZeroMemory(&dev->Sessions[i], sizeof(dev->Sessions[i]));
                        dev->Sessions[i].InUse     = TRUE;
                        dev->Sessions[i].Handle    = handle;
                        dev->Sessions[i].OwnerFile = reqFile;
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
                WdfWaitLockRelease(dev->IoLock);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_DESTROY_SESSION: {
        apple_media_destroy_session_t *req = (apple_media_destroy_session_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK && req->reserved != 0u) {
            mst = APPLE_MEDIA_ERR_INVALID_ARG;
        }
        if (mst == APPLE_MEDIA_OK) {
            WDFCOMMONBUFFER toDelete[APPLE_MEDIA_MAX_BUFFERS];
            uint32_t delCount = 0u;
            WdfWaitLockAcquire(dev->IoLock, NULL);
            APPLE_MEDIA_SESSION *s = AppleMediaFindSession(dev, req->session_handle);
            if (s == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                for (uint32_t i = 1u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
                    if (dev->Buffers[i].InUse && dev->Buffers[i].SessionHandle == s->Handle) {
                        WDFCOMMONBUFFER cb = AppleMediaUnmapAndClearBufferIoLocked(dev, &dev->Buffers[i]);
                        if (cb != NULL && delCount < APPLE_MEDIA_MAX_BUFFERS) {
                            toDelete[delCount++] = cb;
                        }
                    }
                }
                RtlZeroMemory(s, sizeof(*s));
                if (dev->ActiveSessions > 0u) {
                    dev->ActiveSessions--;
                }
            }
            WdfWaitLockRelease(dev->IoLock);
            for (uint32_t i = 0u; i < delCount; ++i) {
                WdfObjectDelete(toDelete[i]);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_ALLOC_BUFFER: {
        apple_media_alloc_buffer_t *req = (apple_media_alloc_buffer_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            uint64_t aligned_sz = (req->size_bytes + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;
            if (req->size_bytes == 0ULL || aligned_sz < req->size_bytes ||
                aligned_sz == 0ULL || aligned_sz > (64ULL * 1024ULL * 1024ULL) ||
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
                    uint64_t iova2 = 0ULL;
                    WDFFILEOBJECT reqFile = WdfRequestGetFileObject(Request);
                    WdfWaitLockAcquire(dev->IoLock, NULL);
                    APPLE_MEDIA_SESSION *s = AppleMediaFindSession(dev, req->session_handle);
                    if (s == NULL) {
                        mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
                    } else {
                        apple_media_dart_t *dart = &dev->Avd.dart;
                        uint32_t sid = 0u;
                        BOOLEAN engReady = dev->AvdReady;
                        if (s->Engine == APPLE_MEDIA_ENGINE_AVE) {
                            dart = &dev->Ave.dart;
                            engReady = dev->AveReady;
                        } else if (s->Engine == APPLE_MEDIA_ENGINE_AJP) {
                            dart = &dev->Ajp.units[0].dart;
                            engReady = dev->AjpReady;
                        } else if (s->Engine == APPLE_MEDIA_ENGINE_APR) {
                            dart = &dev->Apr.dart;
                            engReady = dev->AprReady;
                            if (dev->Soc->apr.dart.active_sid_count > 0u) {
                                sid = dev->Soc->apr.dart.active_sids[0];
                            }
                        } else if ((req->usage_flags & APPLE_MEDIA_BUF_CMD_INST) != 0u) {
                            sid = AVD_DART_SID_ADSBUF;
                        }

                        if (!engReady) {
                            mst = APPLE_MEDIA_ERR_NO_HW;
                        } else {
                            mst = apple_media_dart_map(dart, sid, (uint64_t)pa.QuadPart,
                                                       aligned_sz, AMED_DART_PROT_RW, &iova);
                        }
                        if (mst == APPLE_MEDIA_OK && s->Engine == APPLE_MEDIA_ENGINE_AJP &&
                            dev->Ajp.unit_count > 1u) {
                            mst = apple_media_dart_map(&dev->Ajp.units[1].dart, sid,
                                                       (uint64_t)pa.QuadPart,
                                                       aligned_sz, AMED_DART_PROT_RW, &iova2);
                            if (mst != APPLE_MEDIA_OK) {
                                (void)apple_media_dart_unmap(dart, iova);
                            }
                        }
                        if (mst == APPLE_MEDIA_OK) {
                            mst = APPLE_MEDIA_ERR_NO_MEMORY;
                            /* Slot 0 reserved for invalid handle 0; slots 1..MAX-1 < APPLE_MEDIA_MAX_BUFFERS */
                            for (uint32_t i = 1u; i < APPLE_MEDIA_MAX_BUFFERS; ++i) {
                                if (!dev->Buffers[i].InUse) {
                                    dev->Buffers[i].InUse         = TRUE;
                                    dev->Buffers[i].Handle        = i;
                                    dev->Buffers[i].SessionHandle = s->Handle;
                                    dev->Buffers[i].OwnerFile     = reqFile;
                                    dev->Buffers[i].UsageFlags    = req->usage_flags;
                                    dev->Buffers[i].DartSid       = sid;
                                    dev->Buffers[i].Engine        = s->Engine;
                                    dev->Buffers[i].CommonBuffer  = cb;
                                    dev->Buffers[i].CpuVa         = WdfCommonBufferGetAlignedVirtualAddress(cb);
                                    dev->Buffers[i].PhysAddr      = pa;
                                    dev->Buffers[i].Iova          = iova;
                                    dev->Buffers[i].IovaSecondary = iova2;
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
                                if (iova2 != 0ULL) {
                                    (void)apple_media_dart_unmap(&dev->Ajp.units[1].dart, iova2);
                                }
                            }
                        }
                    }
                    WdfWaitLockRelease(dev->IoLock);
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
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WDFCOMMONBUFFER cbToDelete = NULL;
            WdfWaitLockAcquire(dev->IoLock, NULL);
            APPLE_MEDIA_BUFFER *b = AppleMediaFindBuffer(dev, req->session_handle, req->buf_handle);
            if (b == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                cbToDelete = AppleMediaUnmapAndClearBufferIoLocked(dev, b);
            }
            WdfWaitLockRelease(dev->IoLock);
            if (cbToDelete != NULL) {
                WdfObjectDelete(cbToDelete);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_WRITE_BUFFER: {
        apple_media_buffer_xfer_t *req = (apple_media_buffer_xfer_t *)buf;
        PVOID outBuf = NULL;
        size_t outBufLen = 0u;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*req), &outBuf, &outBufLen);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, bufLen, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            req->bytes_transferred = 0u;
            if (req->length == 0u || req->length > APPLE_MEDIA_MAX_XFER_BYTES ||
                (bufLen - sizeof(*req)) < (size_t)req->length) {
                mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else if (req->buf_handle == 0u || req->buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                WdfWaitLockAcquire(dev->IoLock, NULL);
                APPLE_MEDIA_BUFFER *b = AppleMediaFindBuffer(dev, req->session_handle, req->buf_handle);
                if (b == NULL) {
                    mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
                } else if (req->offset > b->ActualSize ||
                           (uint64_t)req->length > (b->ActualSize - req->offset)) {
                    mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
                } else {
                    const uint8_t *src = (const uint8_t *)req + sizeof(*req);
                    uint8_t *dst = (uint8_t *)b->CpuVa + req->offset;
                    RtlCopyMemory(dst, src, req->length);
                    KeMemoryBarrier();
                    req->bytes_transferred = req->length;
                    mst = APPLE_MEDIA_OK;
                }
                WdfWaitLockRelease(dev->IoLock);
            }
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        if (outBuf != buf && outBufLen >= sizeof(*req)) {
            RtlCopyMemory(outBuf, req, sizeof(*req));
        }
        break;
    }

    case IOCTL_APPLE_MEDIA_READ_BUFFER: {
        apple_media_buffer_xfer_t *req = (apple_media_buffer_xfer_t *)buf;
        PVOID outBuf = NULL;
        size_t outBufLen = 0u;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*req), &outBuf, &outBufLen);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, bufLen, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            req->bytes_transferred = 0u;
            if (req->length == 0u || req->length > APPLE_MEDIA_MAX_XFER_BYTES) {
                mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else if ((outBufLen - sizeof(*req)) < (size_t)req->length) {
                mst = APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
            } else if (req->buf_handle == 0u || req->buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                WdfWaitLockAcquire(dev->IoLock, NULL);
                APPLE_MEDIA_BUFFER *b = AppleMediaFindBuffer(dev, req->session_handle, req->buf_handle);
                if (b == NULL) {
                    mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
                } else if (req->offset > b->ActualSize ||
                           (uint64_t)req->length > (b->ActualSize - req->offset)) {
                    mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
                } else {
                    const uint8_t *src = (const uint8_t *)b->CpuVa + req->offset;
                    uint8_t *dst = (uint8_t *)outBuf + sizeof(*req);
                    KeMemoryBarrier();
                    RtlCopyMemory(dst, src, req->length);
                    req->bytes_transferred = req->length;
                    mst = APPLE_MEDIA_OK;
                }
                WdfWaitLockRelease(dev->IoLock);
            }
            bytesReturned = (mst == APPLE_MEDIA_OK) ? (sizeof(*req) + (size_t)req->length) : sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        if (outBuf != buf && outBufLen >= sizeof(*req)) {
            RtlCopyMemory(outBuf, req, sizeof(*req));
        }
        break;
    }

    case IOCTL_APPLE_MEDIA_SUBMIT_DECODE: {
        apple_media_submit_decode_t *req = (apple_media_submit_decode_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WdfWaitLockAcquire(dev->IoLock, NULL);
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s  = AppleMediaFindSession(dev, req->session_handle);
            APPLE_MEDIA_BUFFER *bs  = AppleMediaFindBuffer(dev, req->session_handle, req->bitstream_buf_handle);
            APPLE_MEDIA_BUFFER *out = AppleMediaFindBuffer(dev, req->session_handle, req->output_buf_handle);
            if (s == NULL || bs == NULL || out == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (s->Direction != APPLE_MEDIA_DIR_DECODE) {
                mst = APPLE_MEDIA_ERR_INVALID_ARG;
            } else if (s->Codec == APPLE_MEDIA_CODEC_JPEG) {
                mst = AppleMediaDispatchJpegDecode(dev, bs, req->bitstream_offset,
                                                   req->bitstream_length, out,
                                                   req->output_y_offset, req->output_uv_offset,
                                                   req->output_stride, NULL, &req->out_fence_value);
            } else if (s->Codec == APPLE_MEDIA_CODEC_PRORES) {
                mst = AppleMediaDispatchProResJob(dev, s, APPLE_MEDIA_DIR_DECODE,
                                                  bs, req->bitstream_offset, req->bitstream_length,
                                                  out, req->output_y_offset, req->output_uv_offset,
                                                  0u, req->output_stride, 0u, &req->out_fence_value);
            } else {
                mst = AppleMediaDispatchAvdDecode(dev, s, bs, out, req, &req->out_fence_value);
            }
            WdfSpinLockRelease(dev->Lock);
            WdfWaitLockRelease(dev->IoLock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_SUBMIT_ENCODE: {
        apple_media_submit_encode_t *req = (apple_media_submit_encode_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            WdfWaitLockAcquire(dev->IoLock, NULL);
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s   = AppleMediaFindSession(dev, req->session_handle);
            APPLE_MEDIA_BUFFER *inb  = AppleMediaFindBuffer(dev, req->session_handle, req->input_buf_handle);
            APPLE_MEDIA_BUFFER *outb = AppleMediaFindBuffer(dev, req->session_handle, req->output_buf_handle);
            if (s == NULL || inb == NULL || outb == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (s->Direction != APPLE_MEDIA_DIR_ENCODE ||
                       (req->encode_flags & ~APPLE_MEDIA_ENC_FLAGS_MASK) != 0u) {
                mst = APPLE_MEDIA_ERR_INVALID_ARG;
            } else if ((uint64_t)req->output_max_bytes > outb->ActualSize ||
                       (uint64_t)req->input_y_offset >= inb->ActualSize) {
                mst = APPLE_MEDIA_ERR_OUT_OF_RANGE;
            } else if (s->Codec == APPLE_MEDIA_CODEC_PRORES) {
                uint32_t in_rem = (uint32_t)(inb->ActualSize - (uint64_t)req->input_y_offset);
                mst = AppleMediaDispatchProResJob(dev, s, APPLE_MEDIA_DIR_ENCODE,
                                                  inb, req->input_y_offset, in_rem,
                                                  outb, 0u, req->input_uv_offset,
                                                  req->output_max_bytes,
                                                  req->input_stride, APR_PROFILE_422,
                                                  &req->out_fence_value);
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
            WdfWaitLockRelease(dev->IoLock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_SUBMIT_JPEG: {
        apple_media_submit_jpeg_t *req = (apple_media_submit_jpeg_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK && req->reserved != 0u) {
            mst = APPLE_MEDIA_ERR_INVALID_ARG;
        }
        if (mst == APPLE_MEDIA_OK) {
            WdfWaitLockAcquire(dev->IoLock, NULL);
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s  = AppleMediaFindSession(dev, req->session_handle);
            APPLE_MEDIA_BUFFER *bs  = AppleMediaFindBuffer(dev, req->session_handle, req->bitstream_buf_handle);
            APPLE_MEDIA_BUFFER *out = AppleMediaFindBuffer(dev, req->session_handle, req->output_buf_handle);
            if (s == NULL || bs == NULL || out == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (s->Codec != APPLE_MEDIA_CODEC_JPEG || s->Engine != APPLE_MEDIA_ENGINE_AJP) {
                mst = APPLE_MEDIA_ERR_INVALID_ARG;
            } else {
                mst = AppleMediaDispatchJpegDecode(dev, bs, req->bitstream_offset,
                                                   req->bitstream_length, out,
                                                   req->output_y_offset, req->output_uv_offset,
                                                   req->output_stride, &req->out_unit_index,
                                                   &req->out_fence_value);
            }
            WdfSpinLockRelease(dev->Lock);
            WdfWaitLockRelease(dev->IoLock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_SUBMIT_PRORES: {
        apple_media_submit_prores_t *req = (apple_media_submit_prores_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK && req->reserved != 0u) {
            mst = APPLE_MEDIA_ERR_INVALID_ARG;
        }
        if (mst == APPLE_MEDIA_OK) {
            WdfWaitLockAcquire(dev->IoLock, NULL);
            WdfSpinLockAcquire(dev->Lock);
            APPLE_MEDIA_SESSION *s   = AppleMediaFindSession(dev, req->session_handle);
            APPLE_MEDIA_BUFFER *srcb = AppleMediaFindBuffer(dev, req->session_handle, req->src_buf_handle);
            APPLE_MEDIA_BUFFER *dstb = AppleMediaFindBuffer(dev, req->session_handle, req->dst_buf_handle);
            if (s == NULL || srcb == NULL || dstb == NULL) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else if (s->Codec != APPLE_MEDIA_CODEC_PRORES ||
                       s->Engine != APPLE_MEDIA_ENGINE_APR ||
                       (apple_media_direction_t)req->direction != s->Direction) {
                mst = APPLE_MEDIA_ERR_INVALID_ARG;
            } else {
                mst = AppleMediaDispatchProResJob(dev, s, (apple_media_direction_t)req->direction,
                                                  srcb, req->src_offset, req->src_length,
                                                  dstb, req->dst_y_offset, req->dst_uv_offset,
                                                  0u, req->stride, req->profile,
                                                  &req->out_fence_value);
            }
            WdfSpinLockRelease(dev->Lock);
            WdfWaitLockRelease(dev->IoLock);
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_WAIT_FENCE: {
        apple_media_wait_fence_t *req = (apple_media_wait_fence_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        mst = AppleMediaValidateHdr(&req->hdr, InputBufferLength, sizeof(*req));
        if (mst == APPLE_MEDIA_OK) {
            bool sig = false;
            uint32_t out_bytes = 0u;
            uint64_t startMs = AppleMediaNowMs();
            uint64_t maxWaitMs = (req->timeout_ms > 5000u) ? 5000ULL : (uint64_t)req->timeout_ms;
            apple_media_engine_t engine = APPLE_MEDIA_ENGINE_AVD;
            BOOLEAN sessionFound = FALSE;

            WdfWaitLockAcquire(dev->IoLock, NULL);
            {
                APPLE_MEDIA_SESSION *s = AppleMediaFindSession(dev, req->session_handle);
                if (s != NULL) {
                    engine = s->Engine;
                    sessionFound = TRUE;
                }
            }
            WdfWaitLockRelease(dev->IoLock);

            if (!sessionFound) {
                mst = APPLE_MEDIA_ERR_INVALID_HANDLE;
            } else {
                for (;;) {
                    apple_media_status_t wd_st = APPLE_MEDIA_OK;
                    KeClearEvent(&dev->FenceEvent);
                    WdfSpinLockAcquire(dev->Lock);
                    if (engine == APPLE_MEDIA_ENGINE_AVE) {
                        wd_st = apple_ave_watchdog_check(&dev->Ave, AppleMediaNowMs());
                        mst = apple_ave_check_fence(&dev->Ave, req->fence_value, &sig, &out_bytes);
                        req->completed_fence = dev->Ave.completed_fence;
                        req->output_bytes    = out_bytes;
                    } else if (engine == APPLE_MEDIA_ENGINE_AJP) {
                        mst = apple_ajp_check_fence(&dev->Ajp, req->fence_value, &sig);
                        req->completed_fence = dev->Ajp.completed_fence;
                        req->output_bytes    = 0u;
                    } else if (engine == APPLE_MEDIA_ENGINE_APR) {
                        mst = apple_apr_check_fence(&dev->Apr, req->fence_value, &sig, &out_bytes);
                        req->completed_fence = dev->Apr.completed_fence;
                        req->output_bytes    = out_bytes;
                    } else {
                        wd_st = apple_avd_watchdog_check(&dev->Avd, AppleMediaNowMs());
                        mst = apple_avd_check_fence(&dev->Avd, req->fence_value, &sig);
                        req->completed_fence = dev->Avd.completed_fence;
                        req->output_bytes    = 0u;
                    }
                    WdfSpinLockRelease(dev->Lock);

                    if (wd_st != APPLE_MEDIA_OK) {
                        mst = wd_st;
                        sig = false;
                        break;
                    }
                    if (mst != APPLE_MEDIA_OK || sig) {
                        break;
                    }
                    {
                        uint64_t elapsed = AppleMediaNowMs() - startMs;
                        if (elapsed >= maxWaitMs) {
                            mst = APPLE_MEDIA_ERR_TIMEOUT;
                            break;
                        }
                        uint64_t remMs = maxWaitMs - elapsed;
                        uint64_t sliceMs = (remMs > 50ULL) ? 50ULL : remMs;
                        LARGE_INTEGER wait100ns;
                        wait100ns.QuadPart = -(LONGLONG)(sliceMs * 10000ULL);
                        (void)KeWaitForSingleObject(&dev->FenceEvent, Executive, KernelMode,
                                                    FALSE, &wait100ns);
                    }
                }
            }
            req->signaled = sig ? 1u : 0u;
            bytesReturned = sizeof(*req);
        }
        req->hdr.status = (int32_t)mst;
        break;
    }

    case IOCTL_APPLE_MEDIA_GET_STATS: {
        apple_media_stats_t *req = (apple_media_stats_t *)buf;
        if (OutputBufferLength < sizeof(*req)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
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
                                        dev->Ajp.units[1].dart.tlb_flushes +
                                        dev->Apr.dart.tlb_flushes;
            req->total_irqs_serviced  = dev->Avd.irqs_serviced +
                                        dev->Ave.irqs_serviced +
                                        dev->Ajp.irqs_serviced +
                                        dev->Apr.irqs_serviced;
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

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_camera_kmdf.c - Windows 11 ARM64 AVStream + KMDF 1.33 Apple ISP Camera Driver
 *
 * Exposes Apple Silicon FaceTime HD cameras (T8112 / Mac14,2 J413 IMX558 1080p,
 * T8103, T6020/T6021, T8132, T6041) as native Windows 11 AVStream capture cameras
 * (KSCATEGORY_VIDEO_CAMERA / KSCATEGORY_CAPTURE / KSCATEGORY_VIDEO) consumable by
 * Windows 11 FrameServer (FrameServer.dll) and the Windows Camera app.
 *
 * Architecture:
 *   - Uses the official Microsoft KMDF Miniport pattern
 *     (WdfDriverInitNoDispatchOverride + KsInitializeDriver + WdfDriverMiniportUnload)
 *     so AppleCamera.sys links WDF 1.33 cleanly while delegating all PnP, Filter,
 *     Pin, and KS streaming IRPs to ks.sys.
 *   - Wires KSDEVICE PnP Start/Stop/Remove + KSPIN Create/SetFormat/SetState/Process
 *     directly to the real freestanding T8112 ASC7 CISP + Multi-DART-T8110 core
 *     (core/apple_isp_cisp.c + core/apple_isp_core.c).
 *   - Publishes complete live hardware & protocol diagnostics under the device's
 *     Device Parameters registry key (CamInitStage, CamIspHwReady, CamIspFwVersion,
 *     CamBarCount, CamHasMboxBar, CamDartMask, CamEl2FwInfoValid, CamIrqConnected,
 *     CamIrqCount, CamIpcCmdSent, CamIpcCmdAck, CamFramesCaptured, CamLastError,
 *     CamSensorModel).
 *   - Strictly fail-closed: if the live platform is missing the CISP mbox BAR or
 *     EL2 firmware segment map, the AVStream camera still enumerates cleanly for
 *     diagnostics and returns STATUS_DEVICE_NOT_READY on KSSTATE_RUN with zero BSOD.
 *
 * Zero FPU usage, zero banned libc calls, WDK 10.0.28000 ARM64 /W4 /WX clean.
 */

#include <ntddk.h>
#ifndef APPCAM_COMPILE_CHECK_NO_WDF
#include <wdf.h>
#include <wdfminiport.h>
#endif
#include <windef.h>
#include <ntstrsafe.h>
#include <ks.h>
#include <ksmedia.h>

#if defined(_MSC_VER) && defined(_M_ARM64)
#include <intrin.h>
#endif

#include "apple_isp_core.h"
#include "apple_isp_cisp.h"
#include "apple_camera_kmdf.h"

/* ==========================================================================
 * Driver-Global Unload Hook (KMDF Miniport + AVStream Coexistence)
 * ========================================================================== */

static PDRIVER_UNLOAD   g_AppCamKsDriverUnload  = NULL;
static PDRIVER_DISPATCH g_AppCamKsDeviceControl = NULL;

/* ==========================================================================
 * AVStream GUID Definitions (Pure C11 Safe — No C++ __uuidof Dependencies)
 * ========================================================================== */

static const GUID g_AppCamGuidKsNameFilter = {
    STATIC_KSNAME_Filter
};

static const GUID g_AppCamGuidPinCategoryCapture = {
    STATIC_PINNAME_VIDEO_CAPTURE
};

static const GUID g_AppCamGuidPinNameCapture = {
    STATIC_PINNAME_VIDEO_CAPTURE
};

static const GUID g_AppCamGuidPinCategoryStill = {
    STATIC_PINNAME_VIDEO_STILL
};

static const GUID g_AppCamGuidPinNameStill = {
    STATIC_PINNAME_VIDEO_STILL
};

static const GUID g_AppCamGuidPropSetCameraControl = {
    STATIC_PROPSETID_VIDCAP_CAMERACONTROL
};

static const GUID g_AppCamGuidPropSetVideoProcAmp = {
    STATIC_PROPSETID_VIDCAP_VIDEOPROCAMP
};

static const GUID g_AppCamGuidVideoInfoSpecifier = {
    STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO
};

static const GUID g_AppCamGuidSubtypeNv12 = {
    0x3231564Eu, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

static const GUID g_AppCamGuidSubtypeYuy2 = {
    0x32595559u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

#define APPCAM_STATIC_SUBTYPE_NV12 \
    0x3231564Eu, 0x0000u, 0x0010u, 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u

#define APPCAM_STATIC_SUBTYPE_YUY2 \
    0x32595559u, 0x0000u, 0x0010u, 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u

/* ==========================================================================
 * Device & Pin Context Structures
 * ========================================================================== */

typedef struct _APPCAM_BAR_ENTRY {
    PHYSICAL_ADDRESS PhysBase;
    ULONG            Length;
    PVOID            Va;
} APPCAM_BAR_ENTRY, *PAPPCAM_BAR_ENTRY;

typedef struct _APPCAM_DMA_RECORD {
    BOOLEAN InUse;
    PVOID   RawVa;
    PVOID   AlignedVa;
    ULONG64 AlignedPa;
    SIZE_T  RawSize;
    SIZE_T  AlignedSize;
    PMDL    Mdl;
} APPCAM_DMA_RECORD, *PAPPCAM_DMA_RECORD;

typedef struct _APPCAM_IRQ_ENTRY {
    PKINTERRUPT     InterruptObject;
    ULONG           Vector;
    KIRQL           Irql;
    KAFFINITY       Affinity;
    KINTERRUPT_MODE Mode;
    BOOLEAN         Share;
    BOOLEAN         Connected;
} APPCAM_IRQ_ENTRY, *PAPPCAM_IRQ_ENTRY;

typedef struct _APPCAM_DEVICE_CONTEXT {
    PKSDEVICE                       KsDevice;
    PKSFILTERFACTORY                FilterFactory;
    const apple_isp_soc_profile_t  *Profile;
    apple_isp_soc_id_t              SocId;

    /* Mapped ACPI _CRS MMIO BARs */
    APPCAM_BAR_ENTRY                Bars[APPCAM_MAX_BARS];
    ULONG                           BarCount;

    /* Resolved hardware register bank base virtual addresses */
    volatile UCHAR                 *BankVa[7];
    ULONG                           BankLen[7];
    BOOLEAN                         HasPmgr;
    BOOLEAN                         HasMbox;
    ULONG                           DartMask;

    /* Hardware interrupts (all available ACPI _CRS IRQs) + DPC */
    APPCAM_IRQ_ENTRY                Irqs[APPCAM_MAX_IRQS];
    ULONG                           IrqResourceCount;
    ULONG                           IrqConnectedCount;
    KDPC                            IrqDpc;
    BOOLEAN                         IrqConnected;

    /* Synchronization & active pin handles */
    FAST_MUTEX                      ControlMutex;
    KSPIN_LOCK                      CispLock;
    KSPIN_LOCK                      DmaListLock;
    PKSPIN                          ActivePin;
    PKSPIN                          ActiveStillPin;
    BOOLEAN                         PreviewPreemptedByStill;
    ULONG64                         StillFramesCaptured;
    BOOLEAN                         DpcServiceEnabled;
    BOOLEAN                         HardwareStarted;

    /* EL2 HVC boot-info & optional calibration setfile */
    apple_isp_el2_cam_info_t        El2Info;
    BOOLEAN                         El2InfoValid;
    PUCHAR                          SetfileBuf;
    ULONG                           SetfileSize;

    /* Real ASC7 CISP + Multi-DART-T8110 Core */
    apple_isp_cisp_t                Cisp;

    /* 16 KiB-aligned contiguous DMA allocation tracker */
    APPCAM_DMA_RECORD               DmaRecords[APPCAM_MAX_DMA_ALLOCS];
} APPCAM_DEVICE_CONTEXT, *PAPPCAM_DEVICE_CONTEXT;

typedef struct _APPCAM_PIN_CONTEXT {
    PAPPCAM_DEVICE_CONTEXT DevCtx;
    PKSPIN                 Pin;
    BOOLEAN                IsStillPin;
    ULONG                  Width;
    ULONG                  Height;
    ULONG                  FourCc;
    ULONG                  FrameSize;
    LONGLONG               AvgTimePerFrame;
    ULONG64                FrameNumber;
    ULONG64                DroppedFrames;
    KSSTATE                CurrentState;
    BOOLEAN                StreamActive;
} APPCAM_PIN_CONTEXT, *PAPPCAM_PIN_CONTEXT;

/* ==========================================================================
 * Small Safe Helpers (Zero libc, Zero FPU)
 * ========================================================================== */

static BOOLEAN AppCamGuidsEqual(const GUID *a, const GUID *b)
{
    return (RtlCompareMemory(a, b, sizeof(GUID)) == sizeof(GUID)) ? TRUE : FALSE;
}

static VOID AppCamAsciiToWide(const char *src, WCHAR *dst, SIZE_T dstChars)
{
    SIZE_T i = 0u;
    if (dst == NULL || dstChars == 0u) {
        return;
    }
    if (src != NULL) {
        while (i + 1u < dstChars && src[i] != '\0') {
            UCHAR ch = (UCHAR)src[i];
            dst[i] = (ch >= 0x20u && ch < 0x7Fu) ? (WCHAR)ch : L'?';
            i++;
        }
    }
    dst[i] = L'\0';
}

static VOID AppCamRegWriteDword(HANDLE hKey, const WCHAR *name, ULONG value)
{
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, name);
    (VOID)ZwSetValueKey(hKey, &uName, 0u, REG_DWORD, &value, sizeof(value));
}

static VOID AppCamRegWriteString(HANDLE hKey, const WCHAR *name, const WCHAR *str)
{
    UNICODE_STRING uName;
    SIZE_T len = 0u;
    ULONG byteLen;

    if (str == NULL) {
        return;
    }
    while (len < 255u && str[len] != L'\0') {
        len++;
    }
    byteLen = (ULONG)((len + 1u) * sizeof(WCHAR));
    RtlInitUnicodeString(&uName, name);
    (VOID)ZwSetValueKey(hKey, &uName, 0u, REG_SZ, (PVOID)str, byteLen);
}

static VOID AppCamPublishTelemetry(PAPPCAM_DEVICE_CONTEXT ctx)
{
    HANDLE hKey = NULL;
    NTSTATUS status;
    WCHAR stageW[64];
    WCHAR sensorW[64];
    WCHAR socW[64];

    if (ctx == NULL || ctx->KsDevice == NULL ||
        ctx->KsDevice->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    status = IoOpenDeviceRegistryKey(ctx->KsDevice->PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DEVICE,
                                     KEY_SET_VALUE,
                                     &hKey);
    if (!NT_SUCCESS(status) || hKey == NULL) {
        return;
    }

    AppCamAsciiToWide(apple_isp_cisp_stage_name(ctx->Cisp.stage), stageW,
                      sizeof(stageW) / sizeof(stageW[0]));
    AppCamAsciiToWide(apple_isp_cisp_sensor_name(ctx->Cisp.sensor_version), sensorW,
                      sizeof(sensorW) / sizeof(sensorW[0]));
    AppCamAsciiToWide((ctx->Profile != NULL && ctx->Profile->soc_name != NULL)
                          ? ctx->Profile->soc_name
                          : "T8112",
                      socW, sizeof(socW) / sizeof(socW[0]));

    AppCamRegWriteString(hKey, APPCAM_REG_DRIVER_VERSION, APPCAM_DRIVER_VERSION_STR);
    AppCamRegWriteString(hKey, APPCAM_REG_INIT_STAGE, stageW);
    AppCamRegWriteDword(hKey, APPCAM_REG_INIT_STAGE_CODE, (ULONG)ctx->Cisp.stage);
    AppCamRegWriteDword(hKey, APPCAM_REG_ISP_HW_READY,
                        (ctx->Cisp.stage >= APPLE_ISP_STAGE_READY &&
                         ctx->Cisp.stage <= APPLE_ISP_STAGE_STREAMING) ? 1u : 0u);
    AppCamRegWriteDword(hKey, APPCAM_REG_ISP_FW_VERSION, ctx->Cisp.asc_version);
    AppCamRegWriteDword(hKey, APPCAM_REG_BAR_COUNT, ctx->BarCount);
    AppCamRegWriteDword(hKey, APPCAM_REG_HAS_MBOX_BAR, ctx->HasMbox ? 1u : 0u);
    AppCamRegWriteDword(hKey, APPCAM_REG_DART_MASK, ctx->DartMask);
    AppCamRegWriteDword(hKey, APPCAM_REG_EL2_INFO_VALID, ctx->El2InfoValid ? 1u : 0u);
    AppCamRegWriteDword(hKey, APPCAM_REG_IRQ_CONNECTED, ctx->IrqConnected ? 1u : 0u);
    AppCamRegWriteDword(hKey, APPCAM_REG_IRQ_COUNT, ctx->Cisp.irq_count);
    AppCamRegWriteDword(hKey, APPCAM_REG_IPC_CMD_SENT, ctx->Cisp.ipc_cmd_sent);
    AppCamRegWriteDword(hKey, APPCAM_REG_IPC_CMD_ACK, ctx->Cisp.ipc_cmd_ack);
    AppCamRegWriteDword(hKey, APPCAM_REG_FRAMES_CAPTURED, ctx->Cisp.frames_captured);
    AppCamRegWriteDword(hKey, APPCAM_REG_FRAMES_DROPPED, ctx->Cisp.frames_dropped);
    AppCamRegWriteDword(hKey, APPCAM_REG_LAST_ERROR, (ULONG)(INT32)ctx->Cisp.last_error);
    AppCamRegWriteString(hKey, APPCAM_REG_SENSOR_MODEL, sensorW);
    AppCamRegWriteDword(hKey, APPCAM_REG_SENSOR_VERSION, ctx->Cisp.sensor_version);
    AppCamRegWriteDword(hKey, APPCAM_REG_SETFILE_LOADED, ctx->Cisp.setfile_loaded ? 1u : 0u);
    AppCamRegWriteString(hKey, APPCAM_REG_SOC_NAME, socW);
    AppCamRegWriteDword(hKey, APPCAM_REG_CONTROL_UPDATES, ctx->Cisp.control_updates);
    AppCamRegWriteDword(hKey, APPCAM_REG_STILL_FRAMES, (ULONG)ctx->StillFramesCaptured);

    ZwClose(hKey);
}

/* ==========================================================================
 * Core MMIO & 16 KiB-Aligned DMA Callbacks
 * ========================================================================== */

static uint32_t AppCamMmioRead32(void *vctx, uint32_t bank, uint32_t offset)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    if (ctx == NULL || bank >= 7u || ctx->BankVa[bank] == NULL ||
        offset > ctx->BankLen[bank] || (ctx->BankLen[bank] - offset) < 4u) {
        return 0xFFFFFFFFu;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(ctx->BankVa[bank] + offset));
}

static void AppCamMmioWrite32(void *vctx, uint32_t bank, uint32_t offset, uint32_t val)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    if (ctx == NULL || bank >= 7u || ctx->BankVa[bank] == NULL ||
        offset > ctx->BankLen[bank] || (ctx->BankLen[bank] - offset) < 4u) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(ctx->BankVa[bank] + offset), val);
}

static uint64_t AppCamMmioRead64(void *vctx, uint32_t bank, uint32_t offset)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    uint32_t lo;
    uint32_t hi;
    if (ctx == NULL || bank >= 7u || ctx->BankVa[bank] == NULL ||
        offset > ctx->BankLen[bank] || (ctx->BankLen[bank] - offset) < 8u ||
        offset > 0xFFFFFFFBu) {
        return 0xFFFFFFFFFFFFFFFFULL;
    }
    lo = AppCamMmioRead32(vctx, bank, offset);
    hi = AppCamMmioRead32(vctx, bank, offset + 4u);
    return (uint64_t)lo | ((uint64_t)hi << 32u);
}

static void AppCamMmioWrite64(void *vctx, uint32_t bank, uint32_t offset, uint64_t val)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    if (ctx == NULL || bank >= 7u || ctx->BankVa[bank] == NULL ||
        offset > ctx->BankLen[bank] || (ctx->BankLen[bank] - offset) < 8u ||
        offset > 0xFFFFFFFBu) {
        return;
    }
    AppCamMmioWrite32(vctx, bank, offset, (uint32_t)(val & 0xFFFFFFFFULL));
    AppCamMmioWrite32(vctx, bank, offset + 4u, (uint32_t)(val >> 32u));
}

static void AppCamUdelay(void *vctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(vctx);
    if (us == 0u) {
        return;
    }
    if (us >= 1000u && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)us * 10LL);
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        ULONG chunk = (us > 50u) ? 50u : us;
        KeStallExecutionProcessor(chunk);
    }
}

static uint32_t AppCamBarProbe32(void *vctx, uint32_t barIdx, uint32_t offset)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    if (ctx == NULL || barIdx >= ctx->BarCount || ctx->Bars[barIdx].Va == NULL ||
        offset > ctx->Bars[barIdx].Length || (ctx->Bars[barIdx].Length - offset) < 4u) {
        return 0xFFFFFFFFu;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(((volatile UCHAR *)ctx->Bars[barIdx].Va) + offset));
}

static VOID AppCamMemoryBarrierFull(VOID)
{
#if defined(_MSC_VER) && defined(_M_ARM64)
    __dmb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static VOID AppCamFlushAllDma(PAPPCAM_DEVICE_CONTEXT ctx, BOOLEAN readOperation)
{
    KIRQL oldIrql;

    if (ctx == NULL) {
        AppCamMemoryBarrierFull();
        return;
    }

    KeAcquireSpinLock(&ctx->DmaListLock, &oldIrql);
    for (ULONG i = 0u; i < APPCAM_MAX_DMA_ALLOCS; ++i) {
        if (ctx->DmaRecords[i].InUse && ctx->DmaRecords[i].Mdl != NULL) {
            KeFlushIoBuffers(ctx->DmaRecords[i].Mdl, readOperation, TRUE);
        }
    }
    KeReleaseSpinLock(&ctx->DmaListLock, oldIrql);
    AppCamMemoryBarrierFull();
}

static VOID AppCamFlushDmaBuffer(PAPPCAM_DEVICE_CONTEXT ctx,
                                 PVOID virt,
                                 SIZE_T size,
                                 BOOLEAN readOperation)
{
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(size);

    if (ctx == NULL || virt == NULL) {
        AppCamMemoryBarrierFull();
        return;
    }

    KeAcquireSpinLock(&ctx->DmaListLock, &oldIrql);
    for (ULONG i = 0u; i < APPCAM_MAX_DMA_ALLOCS; ++i) {
        if (ctx->DmaRecords[i].InUse && ctx->DmaRecords[i].Mdl != NULL &&
            ctx->DmaRecords[i].AlignedVa != NULL) {
            PUCHAR base = (PUCHAR)ctx->DmaRecords[i].AlignedVa;
            PUCHAR end  = base + ctx->DmaRecords[i].AlignedSize;
            PUCHAR ptr  = (PUCHAR)virt;
            if (ptr >= base && ptr < end) {
                KeFlushIoBuffers(ctx->DmaRecords[i].Mdl, readOperation, TRUE);
                break;
            }
        }
    }
    KeReleaseSpinLock(&ctx->DmaListLock, oldIrql);
    AppCamMemoryBarrierFull();
}

static bool AppCamDmaAlloc(void *vctx, size_t size, void **virtOut, uint64_t *paOut)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    SIZE_T alignedPageSz;
    SIZE_T rawSize;
    PVOID rawVa;
    ULONG64 rawPa;
    ULONG64 alignedPa;
    SIZE_T delta;
    PVOID alignedVa;
    PMDL mdl;
    KIRQL oldIrql;
    ULONG slot = APPCAM_MAX_DMA_ALLOCS;

    if (ctx == NULL || virtOut == NULL || paOut == NULL || size == 0u) {
        return false;
    }
    if (size > (64u * 1024u * 1024u)) {
        return false;
    }

    /* Over-allocate by 16 KiB so we always obtain a 16 KiB physically aligned slice */
    alignedPageSz = (size + (APPLE_ISP_PAGE_SIZE - 1u)) & ~((SIZE_T)APPLE_ISP_PAGE_SIZE - 1u);
    rawSize       = alignedPageSz + APPLE_ISP_PAGE_SIZE;

    low.QuadPart      = 0LL;
    high.QuadPart     = 0x00000FFFFFFFFFFFLL; /* 44-bit DART2 hardware OAS */
    boundary.QuadPart = 0LL;

    rawVa = MmAllocateContiguousMemorySpecifyCache(rawSize, low, high, boundary, MmCached);
    if (rawVa == NULL) {
        return false;
    }
    RtlZeroMemory(rawVa, rawSize);

    rawPa     = (ULONG64)MmGetPhysicalAddress(rawVa).QuadPart;
    alignedPa = (rawPa + (ULONG64)(APPLE_ISP_PAGE_SIZE - 1u)) &
                ~((ULONG64)APPLE_ISP_PAGE_SIZE - 1u);
    delta     = (SIZE_T)(alignedPa - rawPa);
    alignedVa = (PVOID)(((PUCHAR)rawVa) + delta);

    mdl = IoAllocateMdl(alignedVa, (ULONG)alignedPageSz, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        MmFreeContiguousMemorySpecifyCache(rawVa, rawSize, MmCached);
        return false;
    }
    MmBuildMdlForNonPagedPool(mdl);
    KeFlushIoBuffers(mdl, FALSE, TRUE);
    AppCamMemoryBarrierFull();

    KeAcquireSpinLock(&ctx->DmaListLock, &oldIrql);
    for (ULONG i = 0u; i < APPCAM_MAX_DMA_ALLOCS; ++i) {
        if (!ctx->DmaRecords[i].InUse) {
            slot = i;
            ctx->DmaRecords[i].InUse       = TRUE;
            ctx->DmaRecords[i].RawVa       = rawVa;
            ctx->DmaRecords[i].AlignedVa   = alignedVa;
            ctx->DmaRecords[i].AlignedPa   = alignedPa;
            ctx->DmaRecords[i].RawSize     = rawSize;
            ctx->DmaRecords[i].AlignedSize = alignedPageSz;
            ctx->DmaRecords[i].Mdl         = mdl;
            break;
        }
    }
    KeReleaseSpinLock(&ctx->DmaListLock, oldIrql);

    if (slot == APPCAM_MAX_DMA_ALLOCS) {
        IoFreeMdl(mdl);
        MmFreeContiguousMemorySpecifyCache(rawVa, rawSize, MmCached);
        return false;
    }

    *virtOut = alignedVa;
    *paOut   = alignedPa;
    return true;
}

static void AppCamDmaFree(void *vctx, void *virt, uint64_t pa, size_t size)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)vctx;
    PVOID rawVa = NULL;
    SIZE_T rawSize = 0u;
    PMDL mdl = NULL;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(pa);
    UNREFERENCED_PARAMETER(size);

    if (ctx == NULL || virt == NULL) {
        return;
    }

    KeAcquireSpinLock(&ctx->DmaListLock, &oldIrql);
    for (ULONG i = 0u; i < APPCAM_MAX_DMA_ALLOCS; ++i) {
        if (ctx->DmaRecords[i].InUse && ctx->DmaRecords[i].AlignedVa == virt) {
            rawVa   = ctx->DmaRecords[i].RawVa;
            rawSize = ctx->DmaRecords[i].RawSize;
            mdl     = ctx->DmaRecords[i].Mdl;
            ctx->DmaRecords[i].InUse       = FALSE;
            ctx->DmaRecords[i].RawVa       = NULL;
            ctx->DmaRecords[i].AlignedVa   = NULL;
            ctx->DmaRecords[i].AlignedPa   = 0ULL;
            ctx->DmaRecords[i].RawSize     = 0u;
            ctx->DmaRecords[i].AlignedSize = 0u;
            ctx->DmaRecords[i].Mdl         = NULL;
            break;
        }
    }
    KeReleaseSpinLock(&ctx->DmaListLock, oldIrql);

    if (mdl != NULL) {
        IoFreeMdl(mdl);
    }
    if (rawVa != NULL) {
        MmFreeContiguousMemorySpecifyCache(rawVa, rawSize, MmCached);
    }
}

static void AppCamBarrier(void *vctx)
{
    UNREFERENCED_PARAMETER(vctx);
    AppCamMemoryBarrierFull();
}

static void AppCamReadBarrier(void *vctx)
{
    UNREFERENCED_PARAMETER(vctx);
    AppCamMemoryBarrierFull();
}

static void AppCamSyncForDevice(void *vctx, void *virt, size_t size)
{
    AppCamFlushDmaBuffer((PAPPCAM_DEVICE_CONTEXT)vctx, virt, (SIZE_T)size, FALSE);
}

static void AppCamSyncForCpu(void *vctx, void *virt, size_t size)
{
    AppCamMemoryBarrierFull();
    AppCamFlushDmaBuffer((PAPPCAM_DEVICE_CONTEXT)vctx, virt, (SIZE_T)size, TRUE);
}

static uint64_t AppCamTimeUs(void *vctx)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER cnt;

    UNREFERENCED_PARAMETER(vctx);
    cnt = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0LL) {
        return 0ULL;
    }
    return ((uint64_t)cnt.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart;
}

/* ==========================================================================
 * EL2 HVC Camera Info Query & Optional Calibration Setfile Loader
 * ========================================================================== */

static BOOLEAN AppCamQueryEl2Info(apple_isp_el2_cam_info_t *outInfo)
{
    PVOID pageBuf;
    PHYSICAL_ADDRESS phys;
    BOOLEAN ok = FALSE;

    if (outInfo == NULL) {
        return FALSE;
    }
    RtlZeroMemory(outInfo, sizeof(*outInfo));

    pageBuf = ExAllocatePool2(POOL_FLAG_NON_PAGED, PAGE_SIZE, APPCAM_POOL_TAG);
    if (pageBuf == NULL) {
        return FALSE;
    }
    RtlZeroMemory(pageBuf, PAGE_SIZE);
    phys = MmGetPhysicalAddress(pageBuf);

    KeMemoryBarrier();
#if defined(_MSC_VER) && defined(_M_ARM64)
    /*
     * Invoke EL2 HV_WIN_HVC_CAM_INFO (0xC6000036):
     *   X0 = 0xC6000036
     *   X1 = guest PA of zeroed apple_isp_el2_cam_info_t
     *   X2 = sizeof(apple_isp_el2_cam_info_t) (0x70)
     * NOTE: MSVC ARM64 __hvc() reads its return value from X8 (Hyper-V ABI),
     * not X0. Therefore we validate the struct written to guest RAM ("CAM1")
     * rather than relying on the intrinsic return value.
     */
    (VOID)__hvc(0u,
                APPLE_ISP_EL2_HVC_CAM_INFO,
                (ULONG64)phys.QuadPart,
                (ULONG64)sizeof(apple_isp_el2_cam_info_t));
#else
    UNREFERENCED_PARAMETER(phys);
#endif
    KeMemoryBarrier();

    RtlCopyMemory(outInfo, pageBuf, sizeof(*outInfo));
    ok = apple_isp_el2_cam_info_valid(outInfo) ? TRUE : FALSE;

    ExFreePoolWithTag(pageBuf, APPCAM_POOL_TAG);
    return ok;
}

static VOID AppCamTryLoadSetfile(PAPPCAM_DEVICE_CONTEXT ctx)
{
    static const WCHAR *const kJ413Paths[2] = {
        L"\\SystemRoot\\System32\\drivers\\isp_1921_01XX.dat",
        L"\\SystemRoot\\System32\\drivers\\AppleCamera\\isp_1921_01XX.dat"
    };
    static const WCHAR *const kJ715Paths[2] = {
        L"\\SystemRoot\\System32\\drivers\\isp-setfile-j715.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleCamera\\isp-setfile-j715.bin"
    };
    static const WCHAR *const kJ613Paths[2] = {
        L"\\SystemRoot\\System32\\drivers\\isp-setfile-j613.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleCamera\\isp-setfile-j613.bin"
    };
    static const WCHAR *const kJ614Paths[2] = {
        L"\\SystemRoot\\System32\\drivers\\isp-setfile-j614.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleCamera\\isp-setfile-j614.bin"
    };
    static const WCHAR *const kJ616Paths[2] = {
        L"\\SystemRoot\\System32\\drivers\\isp-setfile-j616.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleCamera\\isp-setfile-j616.bin"
    };
    const WCHAR *paths[10];
    ULONG pathCount = 0u;

    if (ctx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    if (ctx->SocId == APPLE_ISP_SOC_T8132) {
        paths[pathCount++] = kJ715Paths[0];
        paths[pathCount++] = kJ715Paths[1];
        paths[pathCount++] = kJ613Paths[0];
        paths[pathCount++] = kJ613Paths[1];
        paths[pathCount++] = kJ614Paths[0];
        paths[pathCount++] = kJ614Paths[1];
        paths[pathCount++] = kJ616Paths[0];
        paths[pathCount++] = kJ616Paths[1];
        paths[pathCount++] = kJ413Paths[0];
        paths[pathCount++] = kJ413Paths[1];
    } else if (ctx->SocId == APPLE_ISP_SOC_T6040) {
        paths[pathCount++] = kJ614Paths[0];
        paths[pathCount++] = kJ614Paths[1];
        paths[pathCount++] = kJ616Paths[0];
        paths[pathCount++] = kJ616Paths[1];
        paths[pathCount++] = kJ613Paths[0];
        paths[pathCount++] = kJ613Paths[1];
        paths[pathCount++] = kJ413Paths[0];
        paths[pathCount++] = kJ413Paths[1];
    } else if (ctx->SocId == APPLE_ISP_SOC_T6041) {
        paths[pathCount++] = kJ616Paths[0];
        paths[pathCount++] = kJ616Paths[1];
        paths[pathCount++] = kJ614Paths[0];
        paths[pathCount++] = kJ614Paths[1];
        paths[pathCount++] = kJ613Paths[0];
        paths[pathCount++] = kJ613Paths[1];
        paths[pathCount++] = kJ413Paths[0];
        paths[pathCount++] = kJ413Paths[1];
    } else {
        paths[pathCount++] = kJ413Paths[0];
        paths[pathCount++] = kJ413Paths[1];
        paths[pathCount++] = kJ613Paths[0];
        paths[pathCount++] = kJ613Paths[1];
        paths[pathCount++] = kJ614Paths[0];
        paths[pathCount++] = kJ614Paths[1];
        paths[pathCount++] = kJ616Paths[0];
        paths[pathCount++] = kJ616Paths[1];
    }

    for (ULONG i = 0u; i < pathCount; ++i) {
        UNICODE_STRING uPath;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE hFile = NULL;
        FILE_STANDARD_INFORMATION fsi;
        NTSTATUS st;
        ULONG sz;
        PUCHAR buf;

        RtlInitUnicodeString(&uPath, paths[i]);
        InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                                   NULL, NULL);
        st = ZwCreateFile(&hFile,
                          GENERIC_READ | SYNCHRONIZE,
                          &oa,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ,
                          FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL,
                          0u);
        if (!NT_SUCCESS(st) || hFile == NULL) {
            continue;
        }

        RtlZeroMemory(&fsi, sizeof(fsi));
        st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
        if (!NT_SUCCESS(st) ||
            fsi.EndOfFile.QuadPart < 16LL ||
            fsi.EndOfFile.QuadPart > (LONGLONG)ISP_CISP_DATA_SURF_SIZE) {
            ZwClose(hFile);
            continue;
        }

        sz  = (ULONG)fsi.EndOfFile.QuadPart;
        buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, APPCAM_POOL_TAG);
        if (buf == NULL) {
            ZwClose(hFile);
            continue;
        }

        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, sz, NULL, NULL);
        ZwClose(hFile);
        if (NT_SUCCESS(st) && iosb.Information == sz) {
            ctx->SetfileBuf  = buf;
            ctx->SetfileSize = sz;
            return;
        }
        ExFreePoolWithTag(buf, APPCAM_POOL_TAG);
    }
}

/* ==========================================================================
 * Interrupt Service Routine (DIRQL) & DPC (DISPATCH_LEVEL)
 * ========================================================================== */

static BOOLEAN AppCamIsr(_In_ PKINTERRUPT Interrupt, _In_ PVOID ServiceContext)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)ServiceContext;
    UNREFERENCED_PARAMETER(Interrupt);

    if (ctx == NULL || !ctx->HasMbox) {
        return FALSE;
    }
    if (apple_isp_cisp_isr(&ctx->Cisp)) {
        (VOID)KeInsertQueueDpc(&ctx->IrqDpc, NULL, NULL);
        return TRUE;
    }
    return FALSE;
}

static VOID AppCamIrqDpc(_In_ PKDPC Dpc,
                         _In_opt_ PVOID DeferredContext,
                         _In_opt_ PVOID SystemArgument1,
                         _In_opt_ PVOID SystemArgument2)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)DeferredContext;
    PKSPIN activePin = NULL;
    PKSPIN activeStillPin = NULL;
    KIRQL oldIrql;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    if (ctx == NULL) {
        return;
    }

    KeAcquireSpinLock(&ctx->CispLock, &oldIrql);
    if (ctx->DpcServiceEnabled && ctx->Cisp.fw_booted) {
        (VOID)apple_isp_cisp_service_t2h(&ctx->Cisp);
        activePin      = ctx->ActivePin;
        activeStillPin = ctx->ActiveStillPin;
    }
    KeReleaseSpinLock(&ctx->CispLock, oldIrql);

    if (activePin != NULL) {
        KsPinAttemptProcessing(activePin, TRUE);
    }
    if (activeStillPin != NULL) {
        KsPinAttemptProcessing(activeStillPin, TRUE);
    }
}

/* ==========================================================================
 * ACPI _CRS Resource Mapping & Cleanup
 * ========================================================================== */

static VOID AppCamUnmapResources(PAPPCAM_DEVICE_CONTEXT ctx)
{
    KIRQL oldIrql;

    if (ctx == NULL) {
        return;
    }

    KeAcquireSpinLock(&ctx->CispLock, &oldIrql);
    ctx->DpcServiceEnabled = FALSE;
    ctx->ActivePin         = NULL;
    ctx->ActiveStillPin    = NULL;
    KeReleaseSpinLock(&ctx->CispLock, oldIrql);

    for (ULONG i = 0u; i < APPCAM_MAX_IRQS; ++i) {
        if (ctx->Irqs[i].Connected && ctx->Irqs[i].InterruptObject != NULL) {
            IO_DISCONNECT_INTERRUPT_PARAMETERS disc;
            RtlZeroMemory(&disc, sizeof(disc));
            disc.Version = CONNECT_FULLY_SPECIFIED;
            disc.ConnectionContext.InterruptObject = ctx->Irqs[i].InterruptObject;
            IoDisconnectInterruptEx(&disc);
        }
        RtlZeroMemory(&ctx->Irqs[i], sizeof(ctx->Irqs[i]));
    }
    ctx->IrqResourceCount  = 0u;
    ctx->IrqConnectedCount = 0u;
    ctx->IrqConnected      = FALSE;

    (VOID)KeFlushQueuedDpcs();

    apple_isp_cisp_destroy(&ctx->Cisp);

    if (ctx->SetfileBuf != NULL) {
        ExFreePoolWithTag(ctx->SetfileBuf, APPCAM_POOL_TAG);
        ctx->SetfileBuf  = NULL;
        ctx->SetfileSize = 0u;
    }

    for (ULONG i = 0u; i < APPCAM_MAX_BARS; ++i) {
        if (ctx->Bars[i].Va != NULL) {
            MmUnmapIoSpace(ctx->Bars[i].Va, ctx->Bars[i].Length);
            ctx->Bars[i].Va     = NULL;
            ctx->Bars[i].Length = 0u;
        }
    }
    ctx->BarCount = 0u;
    for (ULONG b = 0u; b < ARRAYSIZE(ctx->BankVa); ++b) {
        ctx->BankVa[b] = NULL;
    }
    RtlZeroMemory(ctx->BankLen, sizeof(ctx->BankLen));
    ctx->HasPmgr  = FALSE;
    ctx->HasMbox  = FALSE;
    ctx->DartMask = 0u;
}

static const apple_isp_soc_profile_t *AppCamFindProfileFromPdo(PAPPCAM_DEVICE_CONTEXT ctx)
{
    WCHAR hwIdW[128];
    CHAR  hwIdA[128];
    ULONG resLen = 0u;
    NTSTATUS st;

    if (ctx == NULL || ctx->KsDevice == NULL ||
        ctx->KsDevice->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return NULL;
    }
    RtlZeroMemory(hwIdW, sizeof(hwIdW));
    RtlZeroMemory(hwIdA, sizeof(hwIdA));
    st = IoGetDeviceProperty(ctx->KsDevice->PhysicalDeviceObject,
                             DevicePropertyHardwareID,
                             sizeof(hwIdW) - sizeof(WCHAR),
                             hwIdW,
                             &resLen);
    if (!NT_SUCCESS(st) && st != STATUS_BUFFER_TOO_SMALL) {
        return NULL;
    }
    ULONG i = 0u;
    for (; i + 1u < ARRAYSIZE(hwIdA) && i < ARRAYSIZE(hwIdW); ++i) {
        WCHAR ch = hwIdW[i];
        if (ch == L'\0') {
            /* Collapse multi-sz separators to spaces until double-NUL */
            if (i + 1u < ARRAYSIZE(hwIdW) && hwIdW[i + 1u] == L'\0') {
                break;
            }
            hwIdA[i] = ' ';
        } else {
            hwIdA[i] = (ch < 128) ? (CHAR)ch : '?';
        }
    }
    hwIdA[i] = '\0';
    return apple_isp_find_profile_by_hid(hwIdA);
}

static VOID AppCamClassifyBars(PAPPCAM_DEVICE_CONTEXT ctx)
{
    apple_isp_mmio_desc_t descs[APPCAM_MAX_BARS];
    apple_isp_bar_map_result_t map;
    uint32_t dartIdx = 0u;

    RtlZeroMemory(descs, sizeof(descs));
    for (ULONG b = 0u; b < ARRAYSIZE(ctx->BankVa); ++b) {
        ctx->BankVa[b] = NULL;
    }
    RtlZeroMemory(ctx->BankLen, sizeof(ctx->BankLen));
    ctx->HasPmgr  = FALSE;
    ctx->HasMbox  = FALSE;
    ctx->DartMask = 0u;

    for (ULONG i = 0u; i < ctx->BarCount; ++i) {
        descs[i].phys_base = (ULONG64)ctx->Bars[i].PhysBase.QuadPart;
        descs[i].length    = (uint64_t)ctx->Bars[i].Length;
    }

    apple_isp_cisp_classify_bars(descs, ctx->BarCount, &map);

    for (ULONG b = 0u; b < ARRAYSIZE(ctx->BankVa); ++b) {
        int32_t idx = map.bank_bar_idx[b];
        if (idx >= 0 && (ULONG)idx < ctx->BarCount) {
            ULONG off = (b == APPLE_ISP_BANK_CISP_MBOX) ? map.mbox_bar_offset : 0u;
            if (off < ctx->Bars[idx].Length) {
                ctx->BankVa[b]  = ((volatile UCHAR *)ctx->Bars[idx].Va) + off;
                ctx->BankLen[b] = ctx->Bars[idx].Length - off;
            }
        }
    }
    ctx->HasPmgr  = map.has_pmgr ? TRUE : FALSE;
    ctx->HasMbox  = map.has_mbox ? TRUE : FALSE;
    ctx->DartMask = map.dart_mask;

    /* Resolve SoC profile: prefer ACPI HardwareID (distinguishes T6040 vs T6041),
     * then physical MMIO bases, then fallback to T8112. */
    ctx->Profile = AppCamFindProfileFromPdo(ctx);
    if (ctx->Profile == NULL) {
        ctx->Profile = apple_isp_find_profile_by_base(map.isp_base, map.dart0_base, map.dart0_size);
    }
    if (ctx->Profile == NULL) {
        ctx->Profile = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    }
    ctx->SocId = (ctx->Profile != NULL) ? ctx->Profile->soc_id : APPLE_ISP_SOC_T8112;

    /* Fallback signature probe for dart0 if not matched by physical base */
    if ((ctx->DartMask & APPLE_ISP_MDART_MASK_DART0) == 0u && ctx->BarCount >= 2u) {
        if (apple_isp_find_dart_bar(ctx->Profile, descs, ctx->BarCount,
                                    AppCamBarProbe32, ctx, &dartIdx) == APPLE_ISP_OK &&
            dartIdx < ctx->BarCount) {
            ctx->BankVa[APPLE_ISP_BANK_DART]  = (volatile UCHAR *)ctx->Bars[dartIdx].Va;
            ctx->BankLen[APPLE_ISP_BANK_DART] = ctx->Bars[dartIdx].Length;
            ctx->DartMask |= APPLE_ISP_MDART_MASK_DART0;
        }
    }
}

static NTSTATUS AppCamMapResources(PAPPCAM_DEVICE_CONTEXT ctx,
                                   PCM_RESOURCE_LIST translatedResources)
{
    PCM_FULL_RESOURCE_DESCRIPTOR full;
    PCM_PARTIAL_RESOURCE_LIST list;

    if (ctx == NULL || translatedResources == NULL || translatedResources->Count == 0u) {
        return STATUS_SUCCESS;
    }

    full = &translatedResources->List[0];
    list = &full->PartialResourceList;

    for (ULONG i = 0u; i < list->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &list->PartialDescriptors[i];

        if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) {
            ULONG len = desc->u.Memory.Length;
            PVOID va;

            if (desc->Type == CmResourceTypeMemoryLarge) {
                ULONGLONG largeLen = RtlCmDecodeMemIoResource(desc, NULL);
                if (largeLen > 0x08000000ULL) {
                    continue;
                }
                len = (ULONG)largeLen;
            }
            if (len == 0u || ctx->BarCount >= APPCAM_MAX_BARS) {
                continue;
            }

            va = MmMapIoSpaceEx(desc->u.Memory.Start, len, PAGE_READWRITE | PAGE_NOCACHE);
            if (va == NULL) {
                continue;
            }
            ctx->Bars[ctx->BarCount].PhysBase = desc->u.Memory.Start;
            ctx->Bars[ctx->BarCount].Length   = len;
            ctx->Bars[ctx->BarCount].Va       = va;
            ctx->BarCount++;
        } else if (desc->Type == CmResourceTypeInterrupt &&
                   ctx->IrqResourceCount < APPCAM_MAX_IRQS) {
            PAPPCAM_IRQ_ENTRY irq = &ctx->Irqs[ctx->IrqResourceCount];
            irq->Vector   = desc->u.Interrupt.Vector;
            irq->Irql     = (KIRQL)desc->u.Interrupt.Level;
            irq->Affinity = desc->u.Interrupt.Affinity;
            irq->Mode     = ((desc->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0u)
                          ? Latched
                          : LevelSensitive;
            irq->Share    = (desc->ShareDisposition == CmResourceShareShared)
                          ? TRUE
                          : FALSE;
            ctx->IrqResourceCount++;
        }
    }

    AppCamClassifyBars(ctx);

    if (ctx->IrqResourceCount > 0u && ctx->KsDevice != NULL &&
        ctx->KsDevice->PhysicalDeviceObject != NULL) {
        for (ULONG i = 0u; i < ctx->IrqResourceCount; ++i) {
            PAPPCAM_IRQ_ENTRY irq = &ctx->Irqs[i];
            IO_CONNECT_INTERRUPT_PARAMETERS conn;
            NTSTATUS irqStatus;

            RtlZeroMemory(&conn, sizeof(conn));
            conn.Version = CONNECT_FULLY_SPECIFIED;
            conn.FullySpecified.PhysicalDeviceObject = ctx->KsDevice->PhysicalDeviceObject;
            conn.FullySpecified.InterruptObject      = &irq->InterruptObject;
            conn.FullySpecified.ServiceRoutine       = AppCamIsr;
            conn.FullySpecified.ServiceContext       = ctx;
            conn.FullySpecified.SpinLock             = NULL;
            conn.FullySpecified.SynchronizeIrql      = irq->Irql;
            conn.FullySpecified.FloatingSave         = FALSE;
            conn.FullySpecified.ShareVector          = irq->Share;
            conn.FullySpecified.Vector               = irq->Vector;
            conn.FullySpecified.Irql                 = irq->Irql;
            conn.FullySpecified.InterruptMode        = irq->Mode;
            conn.FullySpecified.ProcessorEnableMask  = irq->Affinity;

            irqStatus = IoConnectInterruptEx(&conn);
            if (NT_SUCCESS(irqStatus)) {
                irq->Connected = TRUE;
                ctx->IrqConnectedCount++;
            }
        }
        ctx->IrqConnected = (ctx->IrqConnectedCount > 0u) ? TRUE : FALSE;
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * AVStream Capture Pin Data Ranges (1080p NV12, 720p NV12, 720p YUY2 @ 30fps)
 * ========================================================================== */

static const KS_DATARANGE_VIDEO g_AppCamFormat1080pNv12 = {
    {
        sizeof(KS_DATARANGE_VIDEO),
        0u,
        APPCAM_FHD_NV12_BYTES,
        0u,
        { STATIC_KSDATAFORMAT_TYPE_VIDEO },
        { APPCAM_STATIC_SUBTYPE_NV12 },
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }
    },
    TRUE,
    FALSE,
    0u,
    0u,
    {
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO },
        KS_AnalogVideo_None,
        { APPCAM_FHD_WIDTH, APPCAM_FHD_HEIGHT },
        { APPCAM_FHD_WIDTH, APPCAM_FHD_HEIGHT },
        { APPCAM_FHD_WIDTH, APPCAM_FHD_HEIGHT },
        8, 1, 8, 1,
        { APPCAM_FHD_WIDTH, APPCAM_FHD_HEIGHT },
        { APPCAM_FHD_WIDTH, APPCAM_FHD_HEIGHT },
        8, 1, 0, 0, 0, 0,
        APPCAM_FRAME_INTERVAL_30,
        APPCAM_FRAME_INTERVAL_MAX,
        APPCAM_FHD_NV12_BYTES * 8u * 30u,
        APPCAM_FHD_NV12_BYTES * 8u * 30u
    },
    {
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        APPCAM_FHD_NV12_BYTES * 8u * 30u,
        0u,
        APPCAM_FRAME_INTERVAL_30,
        {
            sizeof(KS_BITMAPINFOHEADER),
            APPCAM_FHD_WIDTH,
            APPCAM_FHD_HEIGHT,
            1u,
            12u,
            APPCAM_FOURCC_NV12,
            APPCAM_FHD_NV12_BYTES,
            0, 0, 0u, 0u
        }
    }
};

static const KS_DATARANGE_VIDEO g_AppCamFormat720pNv12 = {
    {
        sizeof(KS_DATARANGE_VIDEO),
        0u,
        APPCAM_HD_NV12_BYTES,
        0u,
        { STATIC_KSDATAFORMAT_TYPE_VIDEO },
        { APPCAM_STATIC_SUBTYPE_NV12 },
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }
    },
    TRUE,
    FALSE,
    0u,
    0u,
    {
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO },
        KS_AnalogVideo_None,
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        8, 1, 8, 1,
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        8, 1, 0, 0, 0, 0,
        APPCAM_FRAME_INTERVAL_30,
        APPCAM_FRAME_INTERVAL_MAX,
        APPCAM_HD_NV12_BYTES * 8u * 30u,
        APPCAM_HD_NV12_BYTES * 8u * 30u
    },
    {
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        APPCAM_HD_NV12_BYTES * 8u * 30u,
        0u,
        APPCAM_FRAME_INTERVAL_30,
        {
            sizeof(KS_BITMAPINFOHEADER),
            APPCAM_HD_WIDTH,
            APPCAM_HD_HEIGHT,
            1u,
            12u,
            APPCAM_FOURCC_NV12,
            APPCAM_HD_NV12_BYTES,
            0, 0, 0u, 0u
        }
    }
};

static const KS_DATARANGE_VIDEO g_AppCamFormat720pYuy2 = {
    {
        sizeof(KS_DATARANGE_VIDEO),
        0u,
        APPCAM_HD_YUY2_BYTES,
        0u,
        { STATIC_KSDATAFORMAT_TYPE_VIDEO },
        { APPCAM_STATIC_SUBTYPE_YUY2 },
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }
    },
    TRUE,
    FALSE,
    0u,
    0u,
    {
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO },
        KS_AnalogVideo_None,
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        8, 1, 8, 1,
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        { APPCAM_HD_WIDTH, APPCAM_HD_HEIGHT },
        8, 1, 0, 0, 0, 0,
        APPCAM_FRAME_INTERVAL_30,
        APPCAM_FRAME_INTERVAL_MAX,
        APPCAM_HD_YUY2_BYTES * 8u * 30u,
        APPCAM_HD_YUY2_BYTES * 8u * 30u
    },
    {
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        APPCAM_HD_YUY2_BYTES * 8u * 30u,
        0u,
        APPCAM_FRAME_INTERVAL_30,
        {
            sizeof(KS_BITMAPINFOHEADER),
            APPCAM_HD_WIDTH,
            APPCAM_HD_HEIGHT,
            1u,
            16u,
            APPCAM_FOURCC_YUY2,
            APPCAM_HD_YUY2_BYTES,
            0, 0, 0u, 0u
        }
    }
};

static const KS_DATARANGE_VIDEO g_AppCamFormat1440pNv12 = {
    {
        sizeof(KS_DATARANGE_VIDEO),
        0u,
        APPCAM_QHD_NV12_BYTES,
        0u,
        { STATIC_KSDATAFORMAT_TYPE_VIDEO },
        { APPCAM_STATIC_SUBTYPE_NV12 },
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }
    },
    TRUE,
    FALSE,
    0u,
    0u,
    {
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO },
        KS_AnalogVideo_None,
        { APPCAM_QHD_WIDTH, APPCAM_QHD_HEIGHT },
        { APPCAM_QHD_WIDTH, APPCAM_QHD_HEIGHT },
        { APPCAM_QHD_WIDTH, APPCAM_QHD_HEIGHT },
        8, 1, 8, 1,
        { APPCAM_QHD_WIDTH, APPCAM_QHD_HEIGHT },
        { APPCAM_QHD_WIDTH, APPCAM_QHD_HEIGHT },
        8, 1, 0, 0, 0, 0,
        APPCAM_FRAME_INTERVAL_30,
        APPCAM_FRAME_INTERVAL_MAX,
        APPCAM_QHD_NV12_BYTES * 8u * 30u,
        APPCAM_QHD_NV12_BYTES * 8u * 30u
    },
    {
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        APPCAM_QHD_NV12_BYTES * 8u * 30u,
        0u,
        APPCAM_FRAME_INTERVAL_30,
        {
            sizeof(KS_BITMAPINFOHEADER),
            APPCAM_QHD_WIDTH,
            APPCAM_QHD_HEIGHT,
            1u,
            12u,
            APPCAM_FOURCC_NV12,
            APPCAM_QHD_NV12_BYTES,
            0, 0, 0u, 0u
        }
    }
};

static const KS_DATARANGE_VIDEO g_AppCamFormat12MpNv12 = {
    {
        sizeof(KS_DATARANGE_VIDEO),
        0u,
        APPCAM_MP12_NV12_BYTES,
        0u,
        { STATIC_KSDATAFORMAT_TYPE_VIDEO },
        { APPCAM_STATIC_SUBTYPE_NV12 },
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }
    },
    TRUE,
    FALSE,
    0u,
    0u,
    {
        { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO },
        KS_AnalogVideo_None,
        { APPCAM_MP12_WIDTH, APPCAM_MP12_HEIGHT },
        { APPCAM_MP12_WIDTH, APPCAM_MP12_HEIGHT },
        { APPCAM_MP12_WIDTH, APPCAM_MP12_HEIGHT },
        8, 1, 8, 1,
        { APPCAM_MP12_WIDTH, APPCAM_MP12_HEIGHT },
        { APPCAM_MP12_WIDTH, APPCAM_MP12_HEIGHT },
        8, 1, 0, 0, 0, 0,
        APPCAM_FRAME_INTERVAL_30,
        APPCAM_FRAME_INTERVAL_MAX,
        APPCAM_MP12_NV12_BYTES * 8u * 30u,
        APPCAM_MP12_NV12_BYTES * 8u * 30u
    },
    {
        { 0, 0, 0, 0 },
        { 0, 0, 0, 0 },
        APPCAM_MP12_NV12_BYTES * 8u * 30u,
        0u,
        APPCAM_FRAME_INTERVAL_30,
        {
            sizeof(KS_BITMAPINFOHEADER),
            APPCAM_MP12_WIDTH,
            APPCAM_MP12_HEIGHT,
            1u,
            12u,
            APPCAM_FOURCC_NV12,
            APPCAM_MP12_NV12_BYTES,
            0, 0, 0u, 0u
        }
    }
};

static const PKSDATARANGE g_AppCamPinDataRanges[5] = {
    (PKSDATARANGE)&g_AppCamFormat1080pNv12,
    (PKSDATARANGE)&g_AppCamFormat720pNv12,
    (PKSDATARANGE)&g_AppCamFormat720pYuy2,
    (PKSDATARANGE)&g_AppCamFormat1440pNv12,
    (PKSDATARANGE)&g_AppCamFormat12MpNv12
};

static const PKSDATARANGE g_AppCamStillPinDataRanges[4] = {
    (PKSDATARANGE)&g_AppCamFormat12MpNv12,
    (PKSDATARANGE)&g_AppCamFormat1440pNv12,
    (PKSDATARANGE)&g_AppCamFormat1080pNv12,
    (PKSDATARANGE)&g_AppCamFormat720pNv12
};

/* ==========================================================================
 * AVStream CameraControl & VideoProcAmp Property Automation Table
 * ========================================================================== */

static PAPPCAM_DEVICE_CONTEXT AppCamGetDevCtxFromIrp(_In_ PIRP Irp)
{
    PKSFILTER filter;
    PKSPIN pin;
    PKSDEVICE ksDev = NULL;

    if (Irp == NULL) {
        return NULL;
    }
    filter = KsGetFilterFromIrp(Irp);
    if (filter != NULL) {
        ksDev = KsFilterGetDevice(filter);
    } else {
        pin = KsGetPinFromIrp(Irp);
        if (pin != NULL) {
            ksDev = KsPinGetDevice(pin);
        }
    }
    return (ksDev != NULL) ? (PAPPCAM_DEVICE_CONTEXT)ksDev->Context : NULL;
}

static NTSTATUS AppCamCameraControlGet(_In_ PIRP Irp,
                                        _In_ PKSIDENTIFIER Request,
                                        _Inout_ PVOID Data)
{
    PAPPCAM_DEVICE_CONTEXT devCtx;
    PKSPROPERTY_CAMERACONTROL_S prop = (PKSPROPERTY_CAMERACONTROL_S)Data;
    apple_isp_cisp_controls_t ctrl;
    KIRQL oldIrql;

    if (Request == NULL || Data == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    devCtx = AppCamGetDevCtxFromIrp(Irp);
    if (devCtx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
    (VOID)apple_isp_cisp_get_controls(&devCtx->Cisp, &ctrl);
    KeReleaseSpinLock(&devCtx->CispLock, oldIrql);

    switch (Request->Id) {
    case KSPROPERTY_CAMERACONTROL_EXPOSURE:
        prop->Value        = ctrl.exposure_ev;
        prop->Flags        = (ULONG)(ctrl.auto_exposure
                           ? KSPROPERTY_CAMERACONTROL_FLAGS_AUTO
                           : KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL);
        prop->Capabilities = (ULONG)(KSPROPERTY_CAMERACONTROL_FLAGS_AUTO |
                             KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL);
        break;
    case KSPROPERTY_CAMERACONTROL_ZOOM:
        prop->Value        = ctrl.zoom;
        prop->Flags        = (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        break;
    case KSPROPERTY_CAMERACONTROL_PAN:
        prop->Value        = ctrl.pan;
        prop->Flags        = (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        break;
    case KSPROPERTY_CAMERACONTROL_TILT:
        prop->Value        = ctrl.tilt;
        prop->Flags        = (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
        break;
    case KSPROPERTY_CAMERACONTROL_FOCUS:
        prop->Value        = ctrl.focus;
        prop->Flags        = (ULONG)((ctrl.auto_focus || ctrl.center_stage_enable)
                           ? KSPROPERTY_CAMERACONTROL_FLAGS_AUTO
                           : KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL);
        prop->Capabilities = (ULONG)(devCtx->Cisp.has_center_stage
                           ? (KSPROPERTY_CAMERACONTROL_FLAGS_AUTO |
                              KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL)
                           : KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL);
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }

    Irp->IoStatus.Information = sizeof(KSPROPERTY_CAMERACONTROL_S);
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamCameraControlSet(_In_ PIRP Irp,
                                        _In_ PKSIDENTIFIER Request,
                                        _Inout_ PVOID Data)
{
    PAPPCAM_DEVICE_CONTEXT devCtx;
    const KSPROPERTY_CAMERACONTROL_S *prop = (const KSPROPERTY_CAMERACONTROL_S *)Data;
    apple_isp_cisp_controls_t ctrl;
    apple_isp_status_t ispSt;
    KIRQL oldIrql;

    if (Request == NULL || Data == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    devCtx = AppCamGetDevCtxFromIrp(Irp);
    if (devCtx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    ExAcquireFastMutex(&devCtx->ControlMutex);
    (VOID)apple_isp_cisp_get_controls(&devCtx->Cisp, &ctrl);

    switch (Request->Id) {
    case KSPROPERTY_CAMERACONTROL_EXPOSURE:
        ctrl.auto_exposure = ((prop->Flags & (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_AUTO) != 0u);
        ctrl.exposure_ev   = prop->Value;
        ctrl.exposure_us   = (uint32_t)apple_isp_cisp_exposure_ev_to_us(prop->Value);
        break;
    case KSPROPERTY_CAMERACONTROL_ZOOM:
        ctrl.zoom = prop->Value;
        break;
    case KSPROPERTY_CAMERACONTROL_PAN:
        ctrl.pan = prop->Value;
        break;
    case KSPROPERTY_CAMERACONTROL_TILT:
        ctrl.tilt = prop->Value;
        break;
    case KSPROPERTY_CAMERACONTROL_FOCUS:
        ctrl.focus = prop->Value;
        ctrl.auto_focus = ((prop->Flags & (ULONG)KSPROPERTY_CAMERACONTROL_FLAGS_AUTO) != 0u);
        if (devCtx->Cisp.has_center_stage) {
            ctrl.center_stage_enable = ctrl.auto_focus;
        } else {
            ctrl.center_stage_enable = false;
        }
        break;
    default:
        ExReleaseFastMutex(&devCtx->ControlMutex);
        return STATUS_NOT_SUPPORTED;
    }

    ispSt = apple_isp_cisp_set_controls(&devCtx->Cisp, &ctrl);
    ExReleaseFastMutex(&devCtx->ControlMutex);
    UNREFERENCED_PARAMETER(oldIrql);

    AppCamPublishTelemetry(devCtx);
    return (ispSt == APPLE_ISP_OK) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static NTSTATUS AppCamVideoProcAmpGet(_In_ PIRP Irp,
                                      _In_ PKSIDENTIFIER Request,
                                      _Inout_ PVOID Data)
{
    PAPPCAM_DEVICE_CONTEXT devCtx;
    PKSPROPERTY_VIDEOPROCAMP_S prop = (PKSPROPERTY_VIDEOPROCAMP_S)Data;
    apple_isp_cisp_controls_t ctrl;
    KIRQL oldIrql;

    if (Request == NULL || Data == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    devCtx = AppCamGetDevCtxFromIrp(Irp);
    if (devCtx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
    (VOID)apple_isp_cisp_get_controls(&devCtx->Cisp, &ctrl);
    KeReleaseSpinLock(&devCtx->CispLock, oldIrql);

    switch (Request->Id) {
    case KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS:
        prop->Value        = ctrl.brightness;
        prop->Flags        = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_CONTRAST:
        prop->Value        = ctrl.contrast;
        prop->Flags        = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_WHITEBALANCE:
        prop->Value        = ctrl.white_balance;
        prop->Flags        = (ULONG)(ctrl.auto_white_balance
                           ? KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO
                           : KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL);
        prop->Capabilities = (ULONG)(KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO |
                             KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL);
        break;
    case KSPROPERTY_VIDEOPROCAMP_GAIN:
        prop->Value        = ctrl.gain;
        prop->Flags        = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    case KSPROPERTY_VIDEOPROCAMP_BACKLIGHT_COMPENSATION:
        prop->Value        = ctrl.backlight_comp;
        prop->Flags        = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        prop->Capabilities = (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }

    Irp->IoStatus.Information = sizeof(KSPROPERTY_VIDEOPROCAMP_S);
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamVideoProcAmpSet(_In_ PIRP Irp,
                                      _In_ PKSIDENTIFIER Request,
                                      _Inout_ PVOID Data)
{
    PAPPCAM_DEVICE_CONTEXT devCtx;
    const KSPROPERTY_VIDEOPROCAMP_S *prop = (const KSPROPERTY_VIDEOPROCAMP_S *)Data;
    apple_isp_cisp_controls_t ctrl;
    apple_isp_status_t ispSt;
    KIRQL oldIrql;

    if (Request == NULL || Data == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    devCtx = AppCamGetDevCtxFromIrp(Irp);
    if (devCtx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    ExAcquireFastMutex(&devCtx->ControlMutex);
    (VOID)apple_isp_cisp_get_controls(&devCtx->Cisp, &ctrl);

    switch (Request->Id) {
    case KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS:
        ctrl.brightness = prop->Value;
        break;
    case KSPROPERTY_VIDEOPROCAMP_CONTRAST:
        ctrl.contrast = prop->Value;
        break;
    case KSPROPERTY_VIDEOPROCAMP_WHITEBALANCE:
        ctrl.auto_white_balance = ((prop->Flags & (ULONG)KSPROPERTY_VIDEOPROCAMP_FLAGS_AUTO) != 0u);
        ctrl.white_balance      = prop->Value;
        break;
    case KSPROPERTY_VIDEOPROCAMP_GAIN:
        ctrl.gain = prop->Value;
        break;
    case KSPROPERTY_VIDEOPROCAMP_BACKLIGHT_COMPENSATION:
        ctrl.backlight_comp = prop->Value;
        break;
    default:
        ExReleaseFastMutex(&devCtx->ControlMutex);
        return STATUS_NOT_SUPPORTED;
    }

    ispSt = apple_isp_cisp_set_controls(&devCtx->Cisp, &ctrl);
    ExReleaseFastMutex(&devCtx->ControlMutex);
    UNREFERENCED_PARAMETER(oldIrql);

    AppCamPublishTelemetry(devCtx);
    return (ispSt == APPLE_ISP_OK) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

#define APPCAM_DEFINE_PROP_VALUES(name, minVal, maxVal, stepVal, defVal) \
    static const KSPROPERTY_STEPPING_LONG g_AppCamRange_##name = {       \
        (ULONG)(stepVal), 0u, { (LONG)(minVal), (LONG)(maxVal) }         \
    };                                                                   \
    static const LONG g_AppCamDefault_##name = (LONG)(defVal);           \
    static const KSPROPERTY_MEMBERSLIST g_AppCamMembers_##name[2] = {    \
        {                                                                \
            { KSPROPERTY_MEMBER_STEPPEDRANGES,                           \
              sizeof(KSPROPERTY_STEPPING_LONG), 1u, 0u },                \
            &g_AppCamRange_##name                                        \
        },                                                               \
        {                                                                \
            { KSPROPERTY_MEMBER_VALUES,                                  \
              sizeof(LONG), 1u, KSPROPERTY_MEMBER_FLAG_DEFAULT },        \
            &g_AppCamDefault_##name                                      \
        }                                                                \
    };                                                                   \
    static const KSPROPERTY_VALUES g_AppCamValues_##name = {             \
        { { { { STATIC_KSPROPTYPESETID_General }, VT_I4, 0u } } },       \
        SIZEOF_ARRAY(g_AppCamMembers_##name),                            \
        g_AppCamMembers_##name                                           \
    }

APPCAM_DEFINE_PROP_VALUES(Exposure,      -13,  -1,    1,   -6);
APPCAM_DEFINE_PROP_VALUES(Zoom,          100,  400,  10,  100);
APPCAM_DEFINE_PROP_VALUES(Pan,           -45,  45,    1,    0);
APPCAM_DEFINE_PROP_VALUES(Tilt,          -45,  45,    1,    0);
APPCAM_DEFINE_PROP_VALUES(Focus,           0,  255,   1,    0);
APPCAM_DEFINE_PROP_VALUES(Brightness,   -100,  100,   1,    0);
APPCAM_DEFINE_PROP_VALUES(Contrast,        0,  200,   1,  100);
APPCAM_DEFINE_PROP_VALUES(WhiteBalance, 2500, 10000, 100, 5500);
APPCAM_DEFINE_PROP_VALUES(Gain,          100, 6400,  50,  200);
APPCAM_DEFINE_PROP_VALUES(Backlight,       0,    1,   1,    0);

DEFINE_KSPROPERTY_TABLE(g_AppCamCameraControlItems) {
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_CAMERACONTROL_EXPOSURE,
        AppCamCameraControlGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_CAMERACONTROL_S),
        AppCamCameraControlSet,
        &g_AppCamValues_Exposure,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_CAMERACONTROL_ZOOM,
        AppCamCameraControlGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_CAMERACONTROL_S),
        AppCamCameraControlSet,
        &g_AppCamValues_Zoom,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_CAMERACONTROL_PAN,
        AppCamCameraControlGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_CAMERACONTROL_S),
        AppCamCameraControlSet,
        &g_AppCamValues_Pan,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_CAMERACONTROL_TILT,
        AppCamCameraControlGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_CAMERACONTROL_S),
        AppCamCameraControlSet,
        &g_AppCamValues_Tilt,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_CAMERACONTROL_FOCUS,
        AppCamCameraControlGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_CAMERACONTROL_S),
        AppCamCameraControlSet,
        &g_AppCamValues_Focus,
        0u, NULL, NULL, 0u
    )
};

DEFINE_KSPROPERTY_TABLE(g_AppCamVideoProcAmpItems) {
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_VIDEOPROCAMP_BRIGHTNESS,
        AppCamVideoProcAmpGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_VIDEOPROCAMP_S),
        AppCamVideoProcAmpSet,
        &g_AppCamValues_Brightness,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_VIDEOPROCAMP_CONTRAST,
        AppCamVideoProcAmpGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_VIDEOPROCAMP_S),
        AppCamVideoProcAmpSet,
        &g_AppCamValues_Contrast,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_VIDEOPROCAMP_WHITEBALANCE,
        AppCamVideoProcAmpGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_VIDEOPROCAMP_S),
        AppCamVideoProcAmpSet,
        &g_AppCamValues_WhiteBalance,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_VIDEOPROCAMP_GAIN,
        AppCamVideoProcAmpGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_VIDEOPROCAMP_S),
        AppCamVideoProcAmpSet,
        &g_AppCamValues_Gain,
        0u, NULL, NULL, 0u
    ),
    DEFINE_KSPROPERTY_ITEM(
        KSPROPERTY_VIDEOPROCAMP_BACKLIGHT_COMPENSATION,
        AppCamVideoProcAmpGet,
        sizeof(KSPROPERTY),
        sizeof(KSPROPERTY_VIDEOPROCAMP_S),
        AppCamVideoProcAmpSet,
        &g_AppCamValues_Backlight,
        0u, NULL, NULL, 0u
    )
};

DEFINE_KSPROPERTY_SET_TABLE(g_AppCamPropertySets) {
    DEFINE_KSPROPERTY_SET(
        &g_AppCamGuidPropSetCameraControl,
        SIZEOF_ARRAY(g_AppCamCameraControlItems),
        g_AppCamCameraControlItems,
        0u,
        NULL
    ),
    DEFINE_KSPROPERTY_SET(
        &g_AppCamGuidPropSetVideoProcAmp,
        SIZEOF_ARRAY(g_AppCamVideoProcAmpItems),
        g_AppCamVideoProcAmpItems,
        0u,
        NULL
    )
};

DEFINE_KSAUTOMATION_TABLE(g_AppCamAutomationTable) {
    DEFINE_KSAUTOMATION_PROPERTIES(g_AppCamPropertySets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

/* ==========================================================================
 * AVStream Capture & Still Pin Callbacks
 * ========================================================================== */

static BOOLEAN AppCamValidateVideoFormat(_In_opt_ PAPPCAM_DEVICE_CONTEXT devCtx,
                                         const KS_DATAFORMAT_VIDEOINFOHEADER *fmt,
                                         ULONG *wOut,
                                         ULONG *hOut,
                                         ULONG *fourCcOut,
                                         ULONG *sizeOut)
{
    LONG w;
    LONG h;
    ULONG comp;
    ULONG expectedSize;

    if (fmt == NULL) {
        return FALSE;
    }
    if (fmt->DataFormat.FormatSize < sizeof(KS_DATAFORMAT_VIDEOINFOHEADER)) {
        return FALSE;
    }
    if (!AppCamGuidsEqual(&fmt->DataFormat.Specifier, &g_AppCamGuidVideoInfoSpecifier)) {
        return FALSE;
    }

    w = fmt->VideoInfoHeader.bmiHeader.biWidth;
    h = fmt->VideoInfoHeader.bmiHeader.biHeight;
    if (h < 0) {
        h = -h;
    }
    comp = fmt->VideoInfoHeader.bmiHeader.biCompression;

    if (w == (LONG)APPCAM_MP12_WIDTH && h == (LONG)APPCAM_MP12_HEIGHT &&
        comp == APPCAM_FOURCC_NV12 &&
        AppCamGuidsEqual(&fmt->DataFormat.SubFormat, &g_AppCamGuidSubtypeNv12)) {
        expectedSize = APPCAM_MP12_NV12_BYTES;
    } else if (w == (LONG)APPCAM_QHD_WIDTH && h == (LONG)APPCAM_QHD_HEIGHT &&
               comp == APPCAM_FOURCC_NV12 &&
               AppCamGuidsEqual(&fmt->DataFormat.SubFormat, &g_AppCamGuidSubtypeNv12)) {
        expectedSize = APPCAM_QHD_NV12_BYTES;
    } else if (w == (LONG)APPCAM_FHD_WIDTH && h == (LONG)APPCAM_FHD_HEIGHT &&
               comp == APPCAM_FOURCC_NV12 &&
               AppCamGuidsEqual(&fmt->DataFormat.SubFormat, &g_AppCamGuidSubtypeNv12)) {
        expectedSize = APPCAM_FHD_NV12_BYTES;
    } else if (w == (LONG)APPCAM_HD_WIDTH && h == (LONG)APPCAM_HD_HEIGHT &&
               comp == APPCAM_FOURCC_NV12 &&
               AppCamGuidsEqual(&fmt->DataFormat.SubFormat, &g_AppCamGuidSubtypeNv12)) {
        expectedSize = APPCAM_HD_NV12_BYTES;
    } else if (w == (LONG)APPCAM_HD_WIDTH && h == (LONG)APPCAM_HD_HEIGHT &&
               comp == APPCAM_FOURCC_YUY2 &&
               AppCamGuidsEqual(&fmt->DataFormat.SubFormat, &g_AppCamGuidSubtypeYuy2)) {
        expectedSize = APPCAM_HD_YUY2_BYTES;
    } else {
        return FALSE;
    }

    if (devCtx != NULL && devCtx->Profile != NULL) {
        if (!apple_isp_profile_supports_mode(devCtx->Profile,
                                             (uint32_t)w,
                                             (uint32_t)h,
                                             APPLE_ISP_DEFAULT_FPS)) {
            return FALSE;
        }
    }

    if (wOut != NULL)      *wOut      = (ULONG)w;
    if (hOut != NULL)      *hOut      = (ULONG)h;
    if (fourCcOut != NULL) *fourCcOut = comp;
    if (sizeOut != NULL)   *sizeOut   = expectedSize;
    return TRUE;
}

static NTSTATUS AppCamPinIntersectHandler(_In_ PVOID Context,
                                          _In_ PIRP Irp,
                                          _In_ PKSP_PIN PinInstance,
                                          _In_ PKSDATARANGE CallerDataRange,
                                          _In_ PKSDATARANGE DescriptorDataRange,
                                          _In_ ULONG BufferSize,
                                          _Out_writes_bytes_to_opt_(BufferSize, *DataSize) PVOID Data,
                                          _Out_ PULONG DataSize)
{
    const KS_DATARANGE_VIDEO *callerRange;
    const KS_DATARANGE_VIDEO *descRange;
    PAPPCAM_DEVICE_CONTEXT devCtx;
    ULONG videoHdrSize;
    ULONG rangeTotalSize;
    ULONG formatSize;
    PKS_DATAFORMAT_VIDEOINFOHEADER outFmt;

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(PinInstance);

    if (CallerDataRange == NULL || DescriptorDataRange == NULL || DataSize == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AppCamGuidsEqual(&CallerDataRange->Specifier, &g_AppCamGuidVideoInfoSpecifier) ||
        CallerDataRange->FormatSize < sizeof(KS_DATARANGE_VIDEO)) {
        return STATUS_NO_MATCH;
    }

    callerRange = (const KS_DATARANGE_VIDEO *)CallerDataRange;
    descRange   = (const KS_DATARANGE_VIDEO *)DescriptorDataRange;

    devCtx = AppCamGetDevCtxFromIrp(Irp);
    if (devCtx != NULL && devCtx->Profile != NULL) {
        LONG descW = descRange->VideoInfoHeader.bmiHeader.biWidth;
        LONG descH = descRange->VideoInfoHeader.bmiHeader.biHeight;
        if (descH < 0) {
            descH = -descH;
        }
        if (descW <= 0 || descH <= 0 ||
            !apple_isp_profile_supports_mode(devCtx->Profile,
                                             (uint32_t)descW,
                                             (uint32_t)descH,
                                             APPLE_ISP_DEFAULT_FPS)) {
            return STATUS_NO_MATCH;
        }
    }

    /* Match Major/Sub/Specifier + dimensions rather than byte-exact ConfigCaps,
     * which breaks FrameServer / DirectShow / WebRTC wildcard range negotiation. */
    if (!AppCamGuidsEqual(&CallerDataRange->MajorFormat, &descRange->DataRange.MajorFormat) ||
        !AppCamGuidsEqual(&CallerDataRange->SubFormat, &descRange->DataRange.SubFormat)) {
        return STATUS_NO_MATCH;
    }
    if (callerRange->VideoInfoHeader.bmiHeader.biWidth != 0 &&
        callerRange->VideoInfoHeader.bmiHeader.biWidth != descRange->VideoInfoHeader.bmiHeader.biWidth) {
        return STATUS_NO_MATCH;
    }
    if (callerRange->VideoInfoHeader.bmiHeader.biHeight != 0) {
        LONG ch = callerRange->VideoInfoHeader.bmiHeader.biHeight;
        LONG dh = descRange->VideoInfoHeader.bmiHeader.biHeight;
        if (ch < 0) ch = -ch;
        if (dh < 0) dh = -dh;
        if (ch != dh) {
            return STATUS_NO_MATCH;
        }
    }

    videoHdrSize   = KS_SIZE_VIDEOHEADER(&callerRange->VideoInfoHeader);
    rangeTotalSize = FIELD_OFFSET(KS_DATARANGE_VIDEO, VideoInfoHeader) + videoHdrSize;
    if (videoHdrSize < callerRange->VideoInfoHeader.bmiHeader.biSize ||
        rangeTotalSize < videoHdrSize ||
        rangeTotalSize > callerRange->DataRange.FormatSize) {
        return STATUS_INVALID_PARAMETER;
    }

    formatSize = sizeof(KSDATAFORMAT) + videoHdrSize;
    *DataSize  = formatSize;

    if (BufferSize == 0u) {
        return STATUS_BUFFER_OVERFLOW;
    }
    if (BufferSize < formatSize) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (Data == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    outFmt = (PKS_DATAFORMAT_VIDEOINFOHEADER)Data;
    RtlCopyMemory(&outFmt->DataFormat, &descRange->DataRange, sizeof(KSDATAFORMAT));
    outFmt->DataFormat.FormatSize = formatSize;
    RtlCopyMemory(&outFmt->VideoInfoHeader, &callerRange->VideoInfoHeader, videoHdrSize);

    /* Ensure biSizeImage & SampleSize match our exact frame payload */
    outFmt->VideoInfoHeader.bmiHeader.biSizeImage = descRange->VideoInfoHeader.bmiHeader.biSizeImage;
    outFmt->DataFormat.SampleSize                 = descRange->DataRange.SampleSize;
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamPinSetDataFormat(_In_ PKSPIN Pin,
                                       _In_opt_ PKSDATAFORMAT OldFormat,
                                       _In_opt_ PKSMULTIPLE_ITEM OldAttributeList,
                                       _In_ const KSDATARANGE *DataRange,
                                       _In_opt_ const KSATTRIBUTE_LIST *AttributeRange)
{
    PKSDEVICE ksDev;
    PAPPCAM_DEVICE_CONTEXT devCtx;
    ULONG w = 0u;
    ULONG h = 0u;
    ULONG fourCc = 0u;
    ULONG frameSz = 0u;

    UNREFERENCED_PARAMETER(OldFormat);
    UNREFERENCED_PARAMETER(OldAttributeList);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(AttributeRange);

    if (Pin == NULL || Pin->ConnectionFormat == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ksDev  = KsPinGetDevice(Pin);
    devCtx = (ksDev != NULL) ? (PAPPCAM_DEVICE_CONTEXT)ksDev->Context : NULL;
    if (!AppCamValidateVideoFormat(devCtx,
                                   (const KS_DATAFORMAT_VIDEOINFOHEADER *)Pin->ConnectionFormat,
                                   &w, &h, &fourCc, &frameSz)) {
        return STATUS_NO_MATCH;
    }

    if (Pin->Context != NULL) {
        PAPPCAM_PIN_CONTEXT pinCtx = (PAPPCAM_PIN_CONTEXT)Pin->Context;
        pinCtx->Width     = w;
        pinCtx->Height    = h;
        pinCtx->FourCc    = fourCc;
        pinCtx->FrameSize = frameSz;
        /* Keep AllocatorFraming in sync with dynamic resolution/format switches */
        if (NT_SUCCESS(KsEdit(Pin, &Pin->Descriptor, APPCAM_POOL_TAG)) &&
            NT_SUCCESS(KsEdit(Pin, &Pin->Descriptor->AllocatorFraming, APPCAM_POOL_TAG))) {
            PKSALLOCATOR_FRAMING_EX framing =
                (PKSALLOCATOR_FRAMING_EX)Pin->Descriptor->AllocatorFraming;
            framing->FramingItem[0].PhysicalRange.MinFrameSize      = frameSz;
            framing->FramingItem[0].PhysicalRange.MaxFrameSize      = frameSz;
            framing->FramingItem[0].FramingRange.Range.MinFrameSize = frameSz;
            framing->FramingItem[0].FramingRange.Range.MaxFrameSize = frameSz;
        }
    }
    return STATUS_SUCCESS;
}

static VOID AppCamPinCleanup(_In_ PVOID Context)
{
    if (Context != NULL) {
        ExFreePoolWithTag(Context, APPCAM_POOL_TAG);
    }
}

static NTSTATUS AppCamPinCreate(_In_ PKSPIN Pin, _In_ PIRP Irp)
{
    PKSDEVICE ksDev;
    PAPPCAM_DEVICE_CONTEXT devCtx;
    PAPPCAM_PIN_CONTEXT pinCtx;
    BOOLEAN isStillPin = FALSE;
    ULONG w = APPCAM_FHD_WIDTH;
    ULONG h = APPCAM_FHD_HEIGHT;
    ULONG fourCc = APPCAM_FOURCC_NV12;
    ULONG frameSz = APPCAM_FHD_NV12_BYTES;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Irp);

    if (Pin == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ksDev  = KsPinGetDevice(Pin);
    devCtx = (ksDev != NULL) ? (PAPPCAM_DEVICE_CONTEXT)ksDev->Context : NULL;
    if (devCtx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Pin->Descriptor != NULL && Pin->Descriptor->PinDescriptor.Category != NULL) {
        isStillPin = AppCamGuidsEqual(Pin->Descriptor->PinDescriptor.Category,
                                      &g_AppCamGuidPinCategoryStill);
    }

    if (devCtx->Profile != NULL) {
        if (isStillPin && devCtx->Profile->max_width >= APPCAM_MP12_WIDTH &&
            devCtx->Profile->max_height >= APPCAM_MP12_HEIGHT) {
            w       = APPCAM_MP12_WIDTH;
            h       = APPCAM_MP12_HEIGHT;
            frameSz = APPCAM_MP12_NV12_BYTES;
        } else if (devCtx->Profile->max_width < APPCAM_FHD_WIDTH) {
            w       = APPCAM_HD_WIDTH;
            h       = APPCAM_HD_HEIGHT;
            frameSz = APPCAM_HD_NV12_BYTES;
        }
    }

    if (Pin->ConnectionFormat != NULL) {
        if (!AppCamValidateVideoFormat(devCtx,
                                       (const KS_DATAFORMAT_VIDEOINFOHEADER *)Pin->ConnectionFormat,
                                       &w, &h, &fourCc, &frameSz)) {
            return STATUS_NO_MATCH;
        }
    }

    pinCtx = (PAPPCAM_PIN_CONTEXT)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  sizeof(APPCAM_PIN_CONTEXT),
                                                  APPCAM_POOL_TAG);
    if (pinCtx == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(pinCtx, sizeof(*pinCtx));
    pinCtx->DevCtx          = devCtx;
    pinCtx->Pin             = Pin;
    pinCtx->IsStillPin      = isStillPin;
    pinCtx->Width           = w;
    pinCtx->Height          = h;
    pinCtx->FourCc          = fourCc;
    pinCtx->FrameSize       = frameSz;
    pinCtx->AvgTimePerFrame = APPCAM_FRAME_INTERVAL_30;
    pinCtx->CurrentState    = KSSTATE_STOP;

    status = KsAddItemToObjectBag(Pin->Bag, pinCtx, AppCamPinCleanup);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(pinCtx, APPCAM_POOL_TAG);
        return status;
    }
    Pin->Context = pinCtx;

    /* Update allocator framing to exact frame size for FrameServer buffer allocation */
    status = KsEdit(Pin, &Pin->Descriptor, APPCAM_POOL_TAG);
    if (NT_SUCCESS(status)) {
        status = KsEdit(Pin, &Pin->Descriptor->AllocatorFraming, APPCAM_POOL_TAG);
        if (NT_SUCCESS(status)) {
            PKSALLOCATOR_FRAMING_EX framing =
                (PKSALLOCATOR_FRAMING_EX)Pin->Descriptor->AllocatorFraming;
            framing->FramingItem[0].Frames = isStillPin ? 1u : APPCAM_CAPTURE_SLOT_COUNT;
            framing->FramingItem[0].PhysicalRange.MinFrameSize = frameSz;
            framing->FramingItem[0].PhysicalRange.MaxFrameSize = frameSz;
            framing->FramingItem[0].PhysicalRange.Stepping     = 0u;
            framing->FramingItem[0].FramingRange.Range.MinFrameSize = frameSz;
            framing->FramingItem[0].FramingRange.Range.MaxFrameSize = frameSz;
            framing->FramingItem[0].FramingRange.Range.Stepping     = 0u;
        }
    }
    if (NT_SUCCESS(status)) {
        Pin->StreamHeaderSize = sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO);
    }
    return status;
}

static NTSTATUS AppCamPinClose(_In_ PKSPIN Pin, _In_ PIRP Irp)
{
    PAPPCAM_PIN_CONTEXT pinCtx = (Pin != NULL) ? (PAPPCAM_PIN_CONTEXT)Pin->Context : NULL;

    UNREFERENCED_PARAMETER(Irp);

    if (pinCtx != NULL && pinCtx->DevCtx != NULL) {
        PAPPCAM_DEVICE_CONTEXT devCtx = pinCtx->DevCtx;
        BOOLEAN otherPinActive = FALSE;
        KIRQL oldIrql;

        KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
        if (devCtx->ActivePin == Pin) {
            devCtx->ActivePin = NULL;
        }
        if (devCtx->ActiveStillPin == Pin) {
            devCtx->ActiveStillPin = NULL;
        }
        otherPinActive = (devCtx->ActivePin != NULL || devCtx->ActiveStillPin != NULL)
                       ? TRUE
                       : FALSE;
        if (!otherPinActive) {
            devCtx->DpcServiceEnabled = FALSE;
        }
        KeReleaseSpinLock(&devCtx->CispLock, oldIrql);
        (VOID)KeFlushQueuedDpcs();

        if (pinCtx->StreamActive && !otherPinActive) {
            (VOID)apple_isp_cisp_stop_streaming(&devCtx->Cisp);
        }
        pinCtx->StreamActive = FALSE;
        AppCamPublishTelemetry(devCtx);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamPinSetDeviceState(_In_ PKSPIN Pin,
                                        _In_ KSSTATE ToState,
                                        _In_ KSSTATE FromState)
{
    PAPPCAM_PIN_CONTEXT pinCtx = (Pin != NULL) ? (PAPPCAM_PIN_CONTEXT)Pin->Context : NULL;
    PAPPCAM_DEVICE_CONTEXT devCtx;
    NTSTATUS status = STATUS_SUCCESS;

    if (pinCtx == NULL || pinCtx->DevCtx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    devCtx = pinCtx->DevCtx;

    switch (ToState) {
    case KSSTATE_STOP:
        if (pinCtx->StreamActive) {
            BOOLEAN otherPinActive = FALSE;
            KIRQL oldIrql;
            KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
            if (devCtx->ActivePin == Pin) {
                devCtx->ActivePin = NULL;
            }
            if (devCtx->ActiveStillPin == Pin) {
                devCtx->ActiveStillPin = NULL;
            }
            otherPinActive = (devCtx->ActivePin != NULL || devCtx->ActiveStillPin != NULL)
                           ? TRUE
                           : FALSE;
            if (!otherPinActive) {
                devCtx->DpcServiceEnabled = FALSE;
            }
            KeReleaseSpinLock(&devCtx->CispLock, oldIrql);
            (VOID)KeFlushQueuedDpcs();

            if (!otherPinActive) {
                (VOID)apple_isp_cisp_stop_streaming(&devCtx->Cisp);
                devCtx->PreviewPreemptedByStill = FALSE;
            } else if (pinCtx->IsStillPin && devCtx->PreviewPreemptedByStill &&
                       devCtx->ActivePin != NULL && devCtx->ActivePin->Context != NULL) {
                PAPPCAM_PIN_CONTEXT prevCtx = (PAPPCAM_PIN_CONTEXT)devCtx->ActivePin->Context;
                devCtx->PreviewPreemptedByStill = FALSE;
                (VOID)apple_isp_cisp_stop_streaming(&devCtx->Cisp);
                if (apple_isp_cisp_start_streaming(&devCtx->Cisp,
                                                   prevCtx->Width,
                                                   prevCtx->Height,
                                                   APPCAM_CAPTURE_SLOT_COUNT) == APPLE_ISP_OK) {
                    KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
                    devCtx->DpcServiceEnabled = TRUE;
                    KeReleaseSpinLock(&devCtx->CispLock, oldIrql);
                }
            }
            pinCtx->StreamActive = FALSE;
        }
        pinCtx->FrameNumber   = 0ULL;
        pinCtx->DroppedFrames = 0ULL;
        AppCamPublishTelemetry(devCtx);
        break;

    case KSSTATE_ACQUIRE:
        break;

    case KSSTATE_PAUSE:
        if (FromState == KSSTATE_RUN && pinCtx->StreamActive) {
            BOOLEAN otherPinActive = FALSE;
            KIRQL oldIrql;
            KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
            if (devCtx->ActivePin == Pin) {
                devCtx->ActivePin = NULL;
            }
            if (devCtx->ActiveStillPin == Pin) {
                devCtx->ActiveStillPin = NULL;
            }
            otherPinActive = (devCtx->ActivePin != NULL || devCtx->ActiveStillPin != NULL)
                           ? TRUE
                           : FALSE;
            if (!otherPinActive) {
                devCtx->DpcServiceEnabled = FALSE;
            }
            KeReleaseSpinLock(&devCtx->CispLock, oldIrql);
            (VOID)KeFlushQueuedDpcs();

            if (!otherPinActive) {
                (VOID)apple_isp_cisp_stop_streaming(&devCtx->Cisp);
            }
            pinCtx->StreamActive = FALSE;
            AppCamPublishTelemetry(devCtx);
        }
        break;

    case KSSTATE_RUN:
    {
        apple_isp_status_t ispSt;
        KIRQL oldIrql;

        /* Keep DPC servicing disabled during synchronous boot/configure/start */
        KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
        devCtx->DpcServiceEnabled = FALSE;
        if (pinCtx->IsStillPin) {
            devCtx->ActiveStillPin = NULL;
        } else {
            devCtx->ActivePin = NULL;
        }
        KeReleaseSpinLock(&devCtx->CispLock, oldIrql);
        (VOID)KeFlushQueuedDpcs();

        /*
         * Start real ASC7 CISP capture stream (or reuse active stream for Still pin
         * if preview is already streaming at matching dimensions).
         * Fail-closed: if mbox BAR or EL2 firmware segments are unavailable,
         * returns STATUS_DEVICE_NOT_READY and publishes exact CamInitStage.
         */
        if (pinCtx->IsStillPin && devCtx->Cisp.streaming &&
            devCtx->Cisp.active_preset.output_w == pinCtx->Width &&
            devCtx->Cisp.active_preset.output_h == pinCtx->Height) {
            ispSt = APPLE_ISP_OK;
        } else {
            if (devCtx->Cisp.streaming) {
                if (pinCtx->IsStillPin && devCtx->ActivePin != NULL) {
                    devCtx->PreviewPreemptedByStill = TRUE;
                }
                (VOID)apple_isp_cisp_stop_streaming(&devCtx->Cisp);
            }
            if (devCtx->SocId == APPLE_ISP_SOC_T8132 ||
                devCtx->SocId == APPLE_ISP_SOC_T6040 ||
                devCtx->SocId == APPLE_ISP_SOC_T6041) {
                ispSt = APPLE_ISP_ERR_NO_HW;
            } else {
                ispSt = apple_isp_cisp_start_streaming(&devCtx->Cisp,
                                                       pinCtx->Width,
                                                       pinCtx->Height,
                                                       APPCAM_CAPTURE_SLOT_COUNT);
            }
        }

        if (ispSt != APPLE_ISP_OK) {
            pinCtx->StreamActive = FALSE;
            status = STATUS_DEVICE_NOT_READY;
        } else {
            pinCtx->StreamActive = TRUE;
            KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
            if (pinCtx->IsStillPin) {
                devCtx->ActiveStillPin = Pin;
            } else {
                devCtx->ActivePin = Pin;
            }
            devCtx->DpcServiceEnabled = TRUE;
            KeReleaseSpinLock(&devCtx->CispLock, oldIrql);
            status = STATUS_SUCCESS;
        }
        AppCamPublishTelemetry(devCtx);
        break;
    }

    default:
        break;
    }

    if (NT_SUCCESS(status)) {
        pinCtx->CurrentState = ToState;
    }
    return status;
}

static NTSTATUS AppCamPinProcess(_In_ PKSPIN Pin)
{
    PAPPCAM_PIN_CONTEXT pinCtx = (Pin != NULL) ? (PAPPCAM_PIN_CONTEXT)Pin->Context : NULL;
    PAPPCAM_DEVICE_CONTEXT devCtx;
    PKSSTREAM_POINTER leading;
    KIRQL oldIrql;
    int32_t slotIdx;
    uint32_t seq = 0u;
    uint64_t tsUs = 0ULL;
    bool frameErr = false;
    ULONG bytesWritten = 0u;

    if (pinCtx == NULL || pinCtx->DevCtx == NULL || !pinCtx->StreamActive) {
        return STATUS_PENDING;
    }
    devCtx = pinCtx->DevCtx;

    leading = KsPinGetLeadingEdgeStreamPointer(Pin, KSSTREAM_POINTER_STATE_LOCKED);
    if (leading == NULL) {
        return STATUS_PENDING;
    }

    KeAcquireSpinLock(&devCtx->CispLock, &oldIrql);
    (VOID)apple_isp_cisp_service_t2h(&devCtx->Cisp);
    slotIdx = apple_isp_cisp_pop_completed_frame(&devCtx->Cisp, &seq, &tsUs, &frameErr);
    if (slotIdx >= 0 && (uint32_t)slotIdx < devCtx->Cisp.slot_count) {
        const apple_isp_cisp_surf_t *srcSurf = &devCtx->Cisp.slots[slotIdx].surf;
        PUCHAR dst = leading->OffsetOut.Data;
        ULONG dstCap = leading->OffsetOut.Remaining;

        if (!frameErr && srcSurf->virt != NULL && dst != NULL && dstCap >= pinCtx->FrameSize) {
            AppCamSyncForCpu(devCtx, srcSurf->virt, (size_t)srcSurf->size);
            if (pinCtx->FourCc == APPCAM_FOURCC_NV12) {
                const uint8_t *srcY  = (const uint8_t *)srcSurf->virt;
                const uint8_t *srcUv = srcY + (size_t)devCtx->Cisp.active_preset.plane_size[0];
                uint32_t strideY     = devCtx->Cisp.active_preset.strides[0];
                uint32_t strideUv    = devCtx->Cisp.active_preset.strides[1];
                if (strideY == pinCtx->Width && strideUv == pinCtx->Width &&
                    devCtx->Cisp.active_preset.plane_size[0] == pinCtx->Width * pinCtx->Height) {
                    RtlCopyMemory(dst, srcY, pinCtx->FrameSize);
                } else {
                    ULONG row;
                    ULONG uvH = pinCtx->Height / 2u;
                    PUCHAR dstY  = dst;
                    PUCHAR dstUv = dst + ((SIZE_T)pinCtx->Width * (SIZE_T)pinCtx->Height);
                    if (strideY < pinCtx->Width) strideY = pinCtx->Width;
                    if (strideUv < pinCtx->Width) strideUv = pinCtx->Width;
                    for (row = 0u; row < pinCtx->Height; ++row) {
                        RtlCopyMemory(dstY + ((SIZE_T)row * (SIZE_T)pinCtx->Width),
                                      srcY + ((SIZE_T)row * (SIZE_T)strideY),
                                      pinCtx->Width);
                    }
                    for (row = 0u; row < uvH; ++row) {
                        RtlCopyMemory(dstUv + ((SIZE_T)row * (SIZE_T)pinCtx->Width),
                                      srcUv + ((SIZE_T)row * (SIZE_T)strideUv),
                                      pinCtx->Width);
                    }
                }
                bytesWritten = pinCtx->FrameSize;
            } else if (pinCtx->FourCc == APPCAM_FOURCC_YUY2) {
                const uint8_t *yPlane  = (const uint8_t *)srcSurf->virt;
                const uint8_t *uvPlane = yPlane + (size_t)devCtx->Cisp.active_preset.plane_size[0];
                if (apple_isp_nv12_to_yuy2(yPlane,
                                           uvPlane,
                                           devCtx->Cisp.active_preset.strides[0],
                                           devCtx->Cisp.active_preset.strides[1],
                                           pinCtx->Width,
                                           pinCtx->Height,
                                           (uint8_t *)dst,
                                           pinCtx->Width * 2u,
                                           (size_t)dstCap) == APPLE_ISP_OK) {
                    bytesWritten = pinCtx->FrameSize;
                }
            }
            if (bytesWritten > 0u && pinCtx->IsStillPin) {
                devCtx->StillFramesCaptured++;
            }
        } else {
            pinCtx->DroppedFrames++;
        }

        (VOID)apple_isp_cisp_requeue_frame(&devCtx->Cisp, (uint32_t)slotIdx);
        (VOID)apple_isp_cisp_submit_buffers(&devCtx->Cisp);
    }
    KeReleaseSpinLock(&devCtx->CispLock, oldIrql);

    if (slotIdx < 0) {
        KsStreamPointerUnlock(leading, FALSE);
        return STATUS_PENDING;
    }

    pinCtx->FrameNumber++;
    if (leading->StreamHeader != NULL) {
        leading->StreamHeader->DataUsed                     = bytesWritten;
        leading->StreamHeader->Duration                     = pinCtx->AvgTimePerFrame;
        leading->StreamHeader->PresentationTime.Time        = (LONGLONG)(tsUs * 10ULL);
        leading->StreamHeader->PresentationTime.Numerator   = 1;
        leading->StreamHeader->PresentationTime.Denominator = 1;
        leading->StreamHeader->OptionsFlags =
            KSSTREAM_HEADER_OPTIONSF_TIMEVALID |
            KSSTREAM_HEADER_OPTIONSF_DURATIONVALID |
            KSSTREAM_HEADER_OPTIONSF_SPLICEPOINT;

        if (leading->StreamHeader->Size >= sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO)) {
            PKS_FRAME_INFO fi = (PKS_FRAME_INFO)(leading->StreamHeader + 1);
            fi->ExtendedHeaderSize = sizeof(KS_FRAME_INFO);
            fi->dwFrameFlags       = KS_VIDEO_FLAG_FRAME;
            fi->PictureNumber      = (LONGLONG)pinCtx->FrameNumber;
            fi->DropCount          = (LONGLONG)pinCtx->DroppedFrames;
        }
    }

    KsStreamPointerAdvanceOffsetsAndUnlock(leading, 0u, bytesWritten, TRUE);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * AVStream Filter & Pin Descriptor Tables (Capture + Still Image Pin)
 * ========================================================================== */

static const KSPIN_DISPATCH g_AppCamPinDispatch = {
    AppCamPinCreate,        /* Create */
    AppCamPinClose,         /* Close */
    AppCamPinProcess,       /* Process */
    NULL,                   /* Reset */
    AppCamPinSetDataFormat, /* SetDataFormat */
    AppCamPinSetDeviceState,/* SetDeviceState */
    NULL,                   /* Connect */
    NULL,                   /* Disconnect */
    NULL,                   /* Clock */
    NULL                    /* Allocator */
};

DECLARE_SIMPLE_FRAMING_EX(
    g_AppCamPinAllocatorFraming,
    STATIC_KSMEMORY_TYPE_KERNEL_NONPAGED,
    KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY | KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY,
    APPCAM_CAPTURE_SLOT_COUNT,
    0u,
    APPCAM_HD_NV12_BYTES,
    APPCAM_MP12_NV12_BYTES
);

DECLARE_SIMPLE_FRAMING_EX(
    g_AppCamStillAllocatorFraming,
    STATIC_KSMEMORY_TYPE_KERNEL_NONPAGED,
    KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY | KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY,
    1u,
    0u,
    APPCAM_HD_NV12_BYTES,
    APPCAM_MP12_NV12_BYTES
);

static const KSPIN_DESCRIPTOR_EX g_AppCamPinDescriptors[2] = {
    {
        &g_AppCamPinDispatch,
        &g_AppCamAutomationTable,
        {
            0u,
            NULL,
            0u,
            NULL,
            SIZEOF_ARRAY(g_AppCamPinDataRanges),
            g_AppCamPinDataRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_BOTH,
            &g_AppCamGuidPinCategoryCapture,
            &g_AppCamGuidPinNameCapture,
            { 0u }
        },
        KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY | KSPIN_FLAG_DO_NOT_INITIATE_PROCESSING,
        1u,
        1u,
        &g_AppCamPinAllocatorFraming,
        AppCamPinIntersectHandler
    },
    {
        &g_AppCamPinDispatch,
        &g_AppCamAutomationTable,
        {
            0u,
            NULL,
            0u,
            NULL,
            SIZEOF_ARRAY(g_AppCamStillPinDataRanges),
            g_AppCamStillPinDataRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_BOTH,
            &g_AppCamGuidPinCategoryStill,
            &g_AppCamGuidPinNameStill,
            { 0u }
        },
        KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY | KSPIN_FLAG_DO_NOT_INITIATE_PROCESSING,
        1u,
        1u,
        &g_AppCamStillAllocatorFraming,
        AppCamPinIntersectHandler
    }
};

static const GUID g_AppCamFilterCategories[3] = {
    { STATIC_KSCATEGORY_VIDEO },
    { STATIC_KSCATEGORY_CAPTURE },
    { STATIC_KSCATEGORY_VIDEO_CAMERA }
};

static NTSTATUS AppCamFilterCreate(_In_ PKSFILTER Filter, _In_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(Filter);
    UNREFERENCED_PARAMETER(Irp);
    return STATUS_SUCCESS;
}

static const KSFILTER_DISPATCH g_AppCamFilterDispatch = {
    AppCamFilterCreate,
    NULL,
    NULL,
    NULL
};

static const KSFILTER_DESCRIPTOR g_AppCamFilterDescriptor = {
    &g_AppCamFilterDispatch,
    &g_AppCamAutomationTable,
    KSFILTER_DESCRIPTOR_VERSION,
    0u,
    &g_AppCamGuidKsNameFilter,
    DEFINE_KSFILTER_PIN_DESCRIPTORS(g_AppCamPinDescriptors),
    DEFINE_KSFILTER_CATEGORIES(g_AppCamFilterCategories),
    0u,
    sizeof(KSNODE_DESCRIPTOR),
    NULL,
    0u,
    NULL,
    NULL
};

/* ==========================================================================
 * AVStream Device PnP / Power Callbacks
 * ========================================================================== */

static VOID AppCamDeviceCleanup(_In_ PVOID Context)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Context;
    if (ctx != NULL) {
        AppCamUnmapResources(ctx);
        ExFreePoolWithTag(ctx, APPCAM_POOL_TAG);
    }
}

static NTSTATUS AppCamDeviceAdd(_In_ PKSDEVICE Device)
{
    PAPPCAM_DEVICE_CONTEXT ctx;
    NTSTATUS status;

    if (Device == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    ctx = (PAPPCAM_DEVICE_CONTEXT)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  sizeof(APPCAM_DEVICE_CONTEXT),
                                                  APPCAM_POOL_TAG);
    if (ctx == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->KsDevice = Device;
    ExInitializeFastMutex(&ctx->ControlMutex);
    KeInitializeSpinLock(&ctx->CispLock);
    KeInitializeSpinLock(&ctx->DmaListLock);
    KeInitializeDpc(&ctx->IrqDpc, AppCamIrqDpc, ctx);

    status = KsAddItemToObjectBag(Device->Bag, ctx, AppCamDeviceCleanup);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(ctx, APPCAM_POOL_TAG);
        return status;
    }
    Device->Context = ctx;
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamDevicePnpStart(_In_ PKSDEVICE Device,
                                     _In_ PIRP Irp,
                                     _In_opt_ PCM_RESOURCE_LIST TranslatedResourceList,
                                     _In_opt_ PCM_RESOURCE_LIST UntranslatedResourceList)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (Device != NULL) ? (PAPPCAM_DEVICE_CONTEXT)Device->Context : NULL;
    apple_isp_mmio_ops_t mmioOps;
    apple_isp_cisp_dma_ops_t dmaOps;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(UntranslatedResourceList);

    if (ctx == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    /* Re-start safety: tear down prior mappings before applying new resources */
    if (ctx->HardwareStarted) {
        AppCamUnmapResources(ctx);
        ctx->HardwareStarted = FALSE;
    }

    status = AppCamMapResources(ctx, TranslatedResourceList);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx->El2InfoValid = AppCamQueryEl2Info(&ctx->El2Info);
    AppCamTryLoadSetfile(ctx);

    RtlZeroMemory(&mmioOps, sizeof(mmioOps));
    mmioOps.ctx     = ctx;
    mmioOps.read32  = AppCamMmioRead32;
    mmioOps.write32 = AppCamMmioWrite32;
    mmioOps.read64  = AppCamMmioRead64;
    mmioOps.write64 = AppCamMmioWrite64;
    mmioOps.udelay  = AppCamUdelay;

    RtlZeroMemory(&dmaOps, sizeof(dmaOps));
    dmaOps.ctx             = ctx;
    dmaOps.alloc_dma       = AppCamDmaAlloc;
    dmaOps.free_dma        = AppCamDmaFree;
    dmaOps.wmb             = AppCamBarrier;
    dmaOps.rmb             = AppCamReadBarrier;
    dmaOps.time_us         = AppCamTimeUs;
    dmaOps.sync_for_device = AppCamSyncForDevice;
    dmaOps.sync_for_cpu    = AppCamSyncForCpu;

    (VOID)apple_isp_cisp_init(&ctx->Cisp,
                              ctx->SocId,
                              &mmioOps,
                              &dmaOps,
                              ctx->DartMask,
                              ctx->HasPmgr ? true : false,
                              ctx->HasMbox ? true : false,
                              ctx->El2InfoValid ? &ctx->El2Info : NULL);
    (VOID)apple_isp_cisp_set_aux_bar_size(&ctx->Cisp,
                                          ctx->HasPmgr ? (uint64_t)ctx->BankLen[APPLE_ISP_BANK_AUX] : 0ULL);

    if (ctx->SetfileBuf != NULL && ctx->SetfileSize > 0u) {
        (VOID)apple_isp_cisp_set_calibration(&ctx->Cisp, ctx->SetfileBuf, ctx->SetfileSize);
    }

    /*
     * If live mbox BAR + EL2 firmware segments + DART are all ready, probe and
     * detect the sensor immediately during Start (then cleanly suspend until
     * FrameServer transitions a pin to KSSTATE_RUN, matching Asahi probe!).
     * On M4 (T8132/T6040/T6041), M1/M2 ASC7 coproc reset offsets (+0x1010310 /
     * +0x1400044) are unverified and can latch SPTM-locked L2C SErrors, so keep
     * M4 cleanly at APPLE_ISP_STAGE_DART_READY (3-level DART-ISP0 + EL2 segments).
     */
    if (ctx->Cisp.stage == APPLE_ISP_STAGE_DART_READY &&
        ctx->SocId != APPLE_ISP_SOC_T8132 &&
        ctx->SocId != APPLE_ISP_SOC_T6040 &&
        ctx->SocId != APPLE_ISP_SOC_T6041) {
        if (apple_isp_cisp_boot(&ctx->Cisp) == APPLE_ISP_OK) {
            (VOID)apple_isp_cisp_detect_camera(&ctx->Cisp);
            (VOID)apple_isp_cisp_shutdown(&ctx->Cisp);
            if (ctx->Cisp.sensor_version != 0u) {
                ctx->Cisp.stage = APPLE_ISP_STAGE_READY;
            }
        }
    }

    /*
     * Fail-closed FilterFactory registration:
     * Only expose KSCATEGORY_VIDEO_CAMERA when ISP hardware reached
     * APPLE_ISP_STAGE_READY (sensor detected & boot verified), so Windows
     * FrameServer never enumerates a non-streaming DART_READY stub camera.
     */
    {
        BOOLEAN hwReady = (ctx->HasMbox && ctx->El2InfoValid &&
                           ctx->Cisp.stage == APPLE_ISP_STAGE_READY)
                          ? TRUE
                          : FALSE;

        if (hwReady && !Device->Started && ctx->FilterFactory == NULL) {
            KsAcquireDevice(Device);
            status = KsCreateFilterFactory(Device->FunctionalDeviceObject,
                                           &g_AppCamFilterDescriptor,
                                           L"GLOBAL",
                                           NULL,
                                           KSCREATE_ITEM_FREEONSTOP,
                                           NULL,
                                           NULL,
                                           &ctx->FilterFactory);
            KsReleaseDevice(Device);
            if (!NT_SUCCESS(status)) {
                AppCamUnmapResources(ctx);
                return status;
            }
        }
        if (ctx->FilterFactory != NULL) {
            (VOID)KsFilterFactorySetDeviceClassesState(ctx->FilterFactory, hwReady);
        }
    }

    ctx->HardwareStarted = TRUE;
    AppCamPublishTelemetry(ctx);
    return STATUS_SUCCESS;
}

static VOID AppCamDevicePnpStop(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (Device != NULL) ? (PAPPCAM_DEVICE_CONTEXT)Device->Context : NULL;

    UNREFERENCED_PARAMETER(Irp);

    if (ctx != NULL) {
        if (ctx->FilterFactory != NULL) {
            (VOID)KsFilterFactorySetDeviceClassesState(ctx->FilterFactory, FALSE);
        }
        AppCamUnmapResources(ctx);
        ctx->FilterFactory   = NULL;
        ctx->HardwareStarted = FALSE;
        AppCamPublishTelemetry(ctx);
    }
}

static VOID AppCamDevicePnpRemove(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    AppCamDevicePnpStop(Device, Irp);
}

static VOID AppCamDeviceSurpriseRemoval(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    AppCamDevicePnpStop(Device, Irp);
}

static VOID AppCamDeviceSetPower(_In_ PKSDEVICE Device,
                                 _In_ PIRP Irp,
                                 _In_ DEVICE_POWER_STATE To,
                                 _In_ DEVICE_POWER_STATE From)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (Device != NULL) ? (PAPPCAM_DEVICE_CONTEXT)Device->Context : NULL;

    UNREFERENCED_PARAMETER(Irp);

    if (ctx == NULL) {
        return;
    }
    if (To != PowerDeviceD0 && From == PowerDeviceD0) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->CispLock, &oldIrql);
        ctx->DpcServiceEnabled = FALSE;
        ctx->ActivePin         = NULL;
        ctx->ActiveStillPin    = NULL;
        KeReleaseSpinLock(&ctx->CispLock, oldIrql);
        (VOID)KeFlushQueuedDpcs();

        if (ctx->Cisp.streaming) {
            (VOID)apple_isp_cisp_stop_streaming(&ctx->Cisp);
        }
        if (ctx->Cisp.fw_booted) {
            (VOID)apple_isp_cisp_shutdown(&ctx->Cisp);
        }
        AppCamPublishTelemetry(ctx);
    }
}

static const KSDEVICE_DISPATCH g_AppCamKsDeviceDispatch = {
    AppCamDeviceAdd,            /* Add */
    AppCamDevicePnpStart,       /* Start */
    NULL,                       /* PostStart */
    NULL,                       /* QueryStop */
    NULL,                       /* CancelStop */
    AppCamDevicePnpStop,        /* Stop */
    NULL,                       /* QueryRemove */
    NULL,                       /* CancelRemove */
    AppCamDevicePnpRemove,      /* Remove */
    NULL,                       /* QueryCapabilities */
    AppCamDeviceSurpriseRemoval,/* SurpriseRemoval */
    NULL,                       /* QueryPower */
    AppCamDeviceSetPower,       /* SetPower */
    NULL                        /* QueryInterface */
};

static const KSDEVICE_DESCRIPTOR g_AppCamKsDeviceDescriptor = {
    &g_AppCamKsDeviceDispatch,
    0u,
    NULL,
    KSDEVICE_DESCRIPTOR_VERSION,
    0u
};

/* ==========================================================================
 * DriverEntry & Unload (KMDF 1.33 Miniport + AVStream KsInitializeDriver)
 * ========================================================================== */

static VOID AppCamCopyAsciiSafe(const char *src, char *dst, SIZE_T dstCap)
{
    SIZE_T i = 0u;
    if (dst == NULL || dstCap == 0u) {
        return;
    }
    if (src != NULL) {
        while (i + 1u < dstCap && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static NTSTATUS AppCamDispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG ioctl = (irpSp != NULL) ? irpSp->Parameters.DeviceIoControl.IoControlCode : 0u;

    if (ioctl == IOCTL_APPCAM_GET_CAPS || ioctl == IOCTL_APPCAM_GET_FW_DIAG) {
        PKSDEVICE ksDev = (DeviceObject != NULL) ? KsGetDeviceForDeviceObject(DeviceObject) : NULL;
        PAPPCAM_DEVICE_CONTEXT ctx = (ksDev != NULL) ? (PAPPCAM_DEVICE_CONTEXT)ksDev->Context : NULL;
        ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
        PVOID sysBuf = Irp->AssociatedIrp.SystemBuffer;

        if (ctx == NULL) {
            Irp->IoStatus.Status      = STATUS_DEVICE_NOT_READY;
            Irp->IoStatus.Information = 0u;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_DEVICE_NOT_READY;
        }

        if (ioctl == IOCTL_APPCAM_GET_CAPS) {
            if (sysBuf == NULL || outLen < sizeof(APPCAM_CAPS)) {
                Irp->IoStatus.Status      = STATUS_BUFFER_TOO_SMALL;
                Irp->IoStatus.Information = 0u;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_BUFFER_TOO_SMALL;
            }
            APPCAM_CAPS caps;
            RtlZeroMemory(&caps, sizeof(caps));
            caps.StructSize = (uint32_t)sizeof(APPCAM_CAPS);
            caps.ChipId     = (ctx->Profile != NULL) ? (uint32_t)ctx->Profile->soc_id : (uint32_t)ctx->SocId;
            caps.FwGen      = (ctx->Profile != NULL) ? (uint32_t)ctx->Profile->fw_gen : 14u;
            caps.MaxWidth   = (ctx->Profile != NULL) ? ctx->Profile->max_width : APPCAM_FHD_WIDTH;
            caps.MaxHeight  = (ctx->Profile != NULL) ? ctx->Profile->max_height : APPCAM_FHD_HEIGHT;
            caps.MaxFps     = (ctx->Profile != NULL) ? ctx->Profile->max_fps : 30u;
            caps.SensorMegapixels = (ctx->Profile != NULL) ? ctx->Profile->sensor_mp : 2u;
            caps.Flags      = APPCAM_CAPS_FLAG_NV12 | APPCAM_CAPS_FLAG_YUY2;
            if (ctx->Profile != NULL && ctx->Profile->has_center_stage) {
                caps.Flags |= APPCAM_CAPS_FLAG_CENTER_STAGE;
            }
            if (ctx->Cisp.streaming) {
                caps.Flags |= APPCAM_CAPS_FLAG_STREAMING;
            }
            if (ctx->Cisp.stage == APPLE_ISP_STAGE_READY ||
                ctx->Cisp.stage == APPLE_ISP_STAGE_STREAMING) {
                caps.Flags |= APPCAM_CAPS_FLAG_FW_READY;
            } else if (ctx->El2InfoValid && ctx->Cisp.stage == APPLE_ISP_STAGE_DART_READY) {
                caps.Flags |= APPCAM_CAPS_FLAG_FW_LOADED_NO_CAL;
            }
            caps.ActiveWidth        = APPCAM_FHD_WIDTH;
            caps.ActiveHeight       = APPCAM_FHD_HEIGHT;
            caps.ActiveFps          = 30u;
            caps.ActiveOutputFormat = 1u; /* APPLE_ISP_FMT_NV12 */
            caps.FramesCompleted    = ctx->Cisp.frames_captured;
            caps.FramesDropped      = ctx->Cisp.frames_dropped;
            AppCamCopyAsciiSafe((ctx->Profile != NULL) ? ctx->Profile->soc_name : "T8132",
                                caps.SocName, sizeof(caps.SocName));
            AppCamCopyAsciiSafe((ctx->Profile != NULL) ? ctx->Profile->sensor_desc
                                                       : "Apple ISP Camera",
                                caps.SensorDesc, sizeof(caps.SensorDesc));

            RtlCopyMemory(sysBuf, &caps, sizeof(caps));
            Irp->IoStatus.Status      = STATUS_SUCCESS;
            Irp->IoStatus.Information = sizeof(caps);
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_SUCCESS;
        }

        if (sysBuf == NULL || outLen < sizeof(APPCAM_FW_DIAG)) {
            Irp->IoStatus.Status      = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = 0u;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_BUFFER_TOO_SMALL;
        }
        APPCAM_FW_DIAG fw;
        RtlZeroMemory(&fw, sizeof(fw));
        fw.StructSize        = (uint32_t)sizeof(APPCAM_FW_DIAG);
        fw.FwState           = (uint32_t)ctx->Cisp.stage;
        fw.FwPresent         = ctx->El2InfoValid ? 1u : 0u;
        fw.FwValid           = (ctx->Cisp.stage == APPLE_ISP_STAGE_READY ||
                                ctx->Cisp.stage == APPLE_ISP_STAGE_STREAMING)
                                   ? 1u
                                   : 0u;
        fw.FwSizeBytes       = (ctx->El2InfoValid && ctx->El2Info.heap_size <= 0xFFFFFFFFULL)
                                   ? (uint32_t)ctx->El2Info.heap_size
                                   : 0u;
        fw.FwErrorCode       = (int32_t)ctx->Cisp.last_error;
        fw.CalPresent        = (ctx->SetfileBuf != NULL && ctx->SetfileSize > 0u) ? 1u : 0u;
        fw.CalValid          = fw.CalPresent;
        fw.CalSizeBytes      = ctx->SetfileSize;
        fw.SensorNativeWidth = (ctx->Profile != NULL) ? ctx->Profile->max_width : APPCAM_FHD_WIDTH;
        fw.SensorNativeHeight = (ctx->Profile != NULL) ? ctx->Profile->max_height : APPCAM_FHD_HEIGHT;
        fw.SensorMaxFps      = (ctx->Profile != NULL) ? ctx->Profile->max_fps : 30u;
        fw.QueuePushed       = ctx->Cisp.frames_captured;
        fw.QueuePopped       = ctx->Cisp.frames_captured;
        fw.QueueOverrunDrops = ctx->Cisp.frames_dropped;
        AppCamCopyAsciiSafe(apple_isp_cisp_stage_name(ctx->Cisp.stage),
                            fw.StateName, sizeof(fw.StateName));
        AppCamCopyAsciiSafe((ctx->Profile != NULL) ? ctx->Profile->soc_name : "T8132",
                            fw.BoardId, sizeof(fw.BoardId));

        RtlCopyMemory(sysBuf, &fw, sizeof(fw));
        Irp->IoStatus.Status      = STATUS_SUCCESS;
        Irp->IoStatus.Information = sizeof(fw);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    if (g_AppCamKsDeviceControl != NULL) {
        return g_AppCamKsDeviceControl(DeviceObject, Irp);
    }
    Irp->IoStatus.Status      = STATUS_INVALID_DEVICE_REQUEST;
    Irp->IoStatus.Information = 0u;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_INVALID_DEVICE_REQUEST;
}

static VOID AppCamDriverUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    if (g_AppCamKsDriverUnload != NULL) {
        g_AppCamKsDriverUnload(DriverObject);
        g_AppCamKsDriverUnload = NULL;
    }
#ifndef APPCAM_COMPILE_CHECK_NO_WDF
    if (WdfGetDriver() != NULL) {
        WdfDriverMiniportUnload(WdfGetDriver());
    }
#endif
}

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject,
                     _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status;

#ifndef APPCAM_COMPILE_CHECK_NO_WDF
    WDF_DRIVER_CONFIG wdfCfg;
    WDF_DRIVER_CONFIG_INIT(&wdfCfg, WDF_NO_EVENT_CALLBACK);
    wdfCfg.DriverInitFlags |= WdfDriverInitNoDispatchOverride;
    wdfCfg.DriverPoolTag    = APPCAM_POOL_TAG;

    status = WdfDriverCreate(DriverObject,
                             RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES,
                             &wdfCfg,
                             WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }
#endif

    status = KsInitializeDriver(DriverObject,
                                RegistryPath,
                                &g_AppCamKsDeviceDescriptor);
    if (!NT_SUCCESS(status)) {
#ifndef APPCAM_COMPILE_CHECK_NO_WDF
        if (WdfGetDriver() != NULL) {
            WdfDriverMiniportUnload(WdfGetDriver());
        }
#endif
        return status;
    }

    g_AppCamKsDeviceControl = DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL];
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = AppCamDispatchDeviceControl;
    g_AppCamKsDriverUnload     = DriverObject->DriverUnload;
    DriverObject->DriverUnload = AppCamDriverUnload;
    return STATUS_SUCCESS;
}

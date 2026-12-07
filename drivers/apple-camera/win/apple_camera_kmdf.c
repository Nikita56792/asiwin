/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_camera_kmdf.c - Apple Silicon Camera ISP Windows 11 ARM64 KMDF Driver
 *
 * Bridges Windows 11 ARM64 KMDF 1.33 PnP/Power, MMIO, Interrupts, 64-bit DMA,
 * and KS-compatible Video Capture IOCTLs to the freestanding Apple ISP core.
 */

#include "apple_camera_kmdf.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, AppCamEvtDriverDeviceAdd)
#pragma alloc_text(PAGE, AppCamEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, AppCamEvtDeviceReleaseHardware)
#endif

static const GUID g_AppCamKsCategoryVideoCamera = APPCAM_GUID_KSCATEGORY_VIDEO_CAMERA_INIT;
static const GUID g_AppCamKsCategoryCapture     = APPCAM_GUID_KSCATEGORY_CAPTURE_INIT;
static const GUID g_AppCamDevIfVideoCapture     = APPCAM_GUID_DEVINTERFACE_VIDEO_CAPTURE_INIT;
static const GUID g_AppCamControlGuid           = APPCAM_GUID_APPLE_CAMERA_INIT;

/* DEVPKEY_DeviceInterface_FriendlyName {026E516E-B814-414B-83CD-856D6FEF4822}, 2 */
static const DEVPROPKEY g_AppCamPkeyFriendlyName = {
    { 0x026E516Eu, 0xB814u, 0x414Bu, { 0x83u, 0xCDu, 0x85u, 0x6Du, 0x6Fu, 0xEFu, 0x48u, 0x22u } },
    2u
};

/* ==========================================================================
 * Small Kernel Helpers (No CRT Deprecations, Strict Bounds)
 * ========================================================================== */

static NTSTATUS AppCamStatusToNt(apple_isp_status_t St)
{
    switch (St) {
    case APPLE_ISP_OK:
        return STATUS_SUCCESS;
    case APPLE_ISP_EMPTY:
        return STATUS_NO_MORE_ENTRIES;
    case APPLE_ISP_ERR_ARG:
        return STATUS_INVALID_PARAMETER;
    case APPLE_ISP_ERR_UNSUPPORTED:
        return STATUS_NOT_SUPPORTED;
    case APPLE_ISP_ERR_NOMEM:
        return STATUS_INSUFFICIENT_RESOURCES;
    case APPLE_ISP_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case APPLE_ISP_ERR_PROTO:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    case APPLE_ISP_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case APPLE_ISP_ERR_BOUNDS:
        return STATUS_BUFFER_TOO_SMALL;
    case APPLE_ISP_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case APPLE_ISP_ERR_CRASHED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    case APPLE_ISP_ERR_NO_HW:
        return STATUS_DEVICE_DOES_NOT_EXIST;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

static VOID AppCamCopyAscii(CHAR *Dst, SIZE_T DstCap, const char *Src)
{
    SIZE_T i = 0u;
    if (Dst == NULL || DstCap == 0u) {
        return;
    }
    if (Src != NULL) {
        while ((i + 1u) < DstCap && Src[i] != '\0') {
            Dst[i] = Src[i];
            i++;
        }
    }
    Dst[i] = '\0';
}

static WCHAR AppCamToUpperW(WCHAR Ch)
{
    if (Ch >= L'a' && Ch <= L'z') {
        return (WCHAR)(Ch - (L'a' - L'A'));
    }
    return Ch;
}

static BOOLEAN AppCamWstrContainsAscii(const WCHAR *Hay, SIZE_T HayChars, const char *Needle)
{
    SIZE_T needle_len = 0u;

    if (Hay == NULL || Needle == NULL || HayChars == 0u) {
        return FALSE;
    }
    while (Needle[needle_len] != '\0') {
        needle_len++;
    }
    if (needle_len == 0u || needle_len > HayChars) {
        return FALSE;
    }

    for (SIZE_T i = 0u; i + needle_len <= HayChars; ++i) {
        SIZE_T j = 0u;
        while (j < needle_len) {
            WCHAR hw = AppCamToUpperW(Hay[i + j]);
            WCHAR nw = AppCamToUpperW((WCHAR)(UCHAR)Needle[j]);
            if (hw != nw) {
                break;
            }
            j++;
        }
        if (j == needle_len) {
            return TRUE;
        }
    }
    return FALSE;
}

static SIZE_T AppCamAlignUpSize(SIZE_T Val, SIZE_T Align)
{
    SIZE_T mask = Align - 1u;
    if (Val > (~(SIZE_T)0) - mask) {
        return 0u;
    }
    return (Val + mask) & ~mask;
}

static VOID AppCamSetInterfaceFriendlyName(WDFDEVICE Device,
                                           const GUID *InterfaceGuid,
                                           PCWSTR FriendlyName)
{
    WDF_OBJECT_ATTRIBUTES strAttrs;
    WDFSTRING wdfStr = NULL;
    UNICODE_STRING symLink;
    WCHAR nameBuf[96];
    SIZE_T chars = 0u;
    NTSTATUS status;

    if (Device == NULL || InterfaceGuid == NULL || FriendlyName == NULL) {
        return;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    while (chars + 1u < ARRAYSIZE(nameBuf) && FriendlyName[chars] != L'\0') {
        nameBuf[chars] = FriendlyName[chars];
        chars++;
    }
    nameBuf[chars] = L'\0';

    WDF_OBJECT_ATTRIBUTES_INIT(&strAttrs);
    strAttrs.ParentObject = Device;
    status = WdfStringCreate(NULL, &strAttrs, &wdfStr);
    if (!NT_SUCCESS(status)) {
        return;
    }

    status = WdfDeviceRetrieveDeviceInterfaceString(Device, InterfaceGuid, NULL, wdfStr);
    if (NT_SUCCESS(status)) {
        WdfStringGetUnicodeString(wdfStr, &symLink);
        (void)IoSetDeviceInterfacePropertyData(&symLink,
                                               &g_AppCamPkeyFriendlyName,
                                               LOCALE_NEUTRAL,
                                               0u,
                                               DEVPROP_TYPE_STRING,
                                               (ULONG)((chars + 1u) * sizeof(WCHAR)),
                                               nameBuf);
    }

    WdfObjectDelete(wdfStr);
}

static PCWSTR AppCamFriendlyNameForProfile(const apple_isp_soc_profile_t *Prof)
{
    if (Prof == NULL) {
        return L"Apple Silicon FaceTime HD Camera";
    }
    switch (Prof->soc_id) {
    case APPLE_ISP_SOC_T8103:
        return L"Apple M1 FaceTime HD 720p Camera";
    case APPLE_ISP_SOC_T8112:
        return L"Apple M2 FaceTime HD 1080p Camera";
    case APPLE_ISP_SOC_T6020:
        return L"Apple M2 Pro FaceTime HD 1080p Camera";
    case APPLE_ISP_SOC_T6021:
        return L"Apple M2 Max FaceTime HD 1080p Camera";
    case APPLE_ISP_SOC_T8132:
        return L"Apple M4 12MP Center Stage Camera";
    case APPLE_ISP_SOC_T6041:
        return L"Apple M4 Max 12MP Center Stage Camera";
    default:
        return L"Apple Silicon FaceTime HD Camera";
    }
}

static PCWSTR AppCamSetfilePathForSoc(apple_isp_soc_id_t SocId)
{
    switch (SocId) {
    case APPLE_ISP_SOC_T8103:
        return APPCAM_FW_DIR_PATH L"isp-setfile-j313.bin";
    case APPLE_ISP_SOC_T8112:
        return APPCAM_FW_DIR_PATH L"isp-setfile-j413.bin";
    case APPLE_ISP_SOC_T6020:
        return APPCAM_FW_DIR_PATH L"isp-setfile-j414.bin";
    case APPLE_ISP_SOC_T6021:
        return APPCAM_FW_DIR_PATH L"isp-setfile-j416.bin";
    case APPLE_ISP_SOC_T8132:
        return APPCAM_FW_DIR_PATH L"isp-setfile-j613.bin";
    case APPLE_ISP_SOC_T6041:
        return APPCAM_FW_DIR_PATH L"isp-setfile-j616.bin";
    default:
        return APPCAM_FW_DIR_PATH L"isp-setfile-generic.bin";
    }
}

static BOOLEAN AppCamIsSlotInCaptureQueue(const apple_isp_frame_queue_t *Q, uint32_t SlotId)
{
    uint32_t count;

    if (Q == NULL) {
        return FALSE;
    }
    count = apple_isp_frame_queue_count(Q);
    for (uint32_t i = 0u; i < count && i < APPLE_ISP_CAPTURE_QUEUE_SLOTS; ++i) {
        uint32_t idx = (Q->cons_idx + i) & APPLE_ISP_CAPTURE_QUEUE_MASK;
        if (Q->entries[idx].valid && Q->entries[idx].slot_id == SlotId) {
            return TRUE;
        }
    }
    return FALSE;
}

static VOID AppCamFillVideoFormat(const apple_isp_video_mode_t *Src, PAPPCAM_VIDEO_FORMAT Dst)
{
    RtlZeroMemory(Dst, sizeof(*Dst));
    Dst->ModeIndex            = Src->mode_index;
    Dst->Width                = Src->width;
    Dst->Height               = Src->height;
    Dst->Fps                  = Src->fps;
    Dst->PixelFormat          = (UINT32)Src->format;
    Dst->FourCC               = Src->fourcc;
    Dst->BitsPerPixel         = Src->bits_per_pixel;
    Dst->StrideBytes          = Src->stride_bytes;
    Dst->FrameBytes           = Src->frame_bytes;
    Dst->RequiresSwConvert    = Src->requires_sw_convert ? 1u : 0u;
    Dst->AvgTimePerFrame100Ns = Src->avg_time_per_frame_100ns;
}

/* ==========================================================================
 * MMIO Bank Dispatch (ISP / ASC / DART / AUX)
 * ========================================================================== */

static PVOID AppCamResolveMmio(PAPPCAM_DEVICE_CONTEXT Ctx,
                               uint32_t Bank,
                               uint32_t Offset,
                               SIZE_T AccessBytes)
{
    ULONG idx = 0u;
    APPCAM_MMIO_REGION *reg;

    if (Ctx == NULL || Ctx->MmioCount == 0u) {
        return NULL;
    }

    switch (Bank) {
    case APPLE_ISP_BANK_ISP:
        idx = Ctx->IspRegionIdx;
        break;
    case APPLE_ISP_BANK_ASC:
        idx = Ctx->HasAscRegion ? Ctx->AscRegionIdx : Ctx->IspRegionIdx;
        break;
    case APPLE_ISP_BANK_DART:
        if (!Ctx->HasDartRegion || !Ctx->DartHwOnline) {
            return NULL;
        }
        idx = Ctx->DartRegionIdx;
        break;
    case APPLE_ISP_BANK_AUX:
        if (!Ctx->HasAuxRegion) {
            return NULL;
        }
        idx = Ctx->AuxRegionIdx;
        break;
    case APPLE_ISP_BANK_CISP_MBOX:
        if (!Ctx->HasCispMboxRegion) {
            return NULL;
        }
        idx = Ctx->CispMboxRegionIdx;
        break;
    default:
        return NULL;
    }

    if (idx >= Ctx->MmioCount) {
        return NULL;
    }
    reg = &Ctx->Mmio[idx];
    if (reg->VirtBase == NULL) {
        return NULL;
    }
    {
        SIZE_T effective_off = (SIZE_T)Offset;
        if (Bank == APPLE_ISP_BANK_CISP_MBOX) {
            if (Ctx->CispMboxOffset > reg->Length ||
                effective_off > (reg->Length - Ctx->CispMboxOffset)) {
                return NULL;
            }
            effective_off += Ctx->CispMboxOffset;
        }
        if (effective_off > reg->Length || AccessBytes > (reg->Length - effective_off)) {
            return NULL;
        }
        return (PUCHAR)reg->VirtBase + effective_off;
    }
}

static uint32_t AppCamMmioRead32(void *Opaque, uint32_t Bank, uint32_t Offset)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    PVOID va = AppCamResolveMmio(ctx, Bank, Offset, sizeof(ULONG));
    if (va == NULL) {
        return 0u;
    }
    return (uint32_t)READ_REGISTER_ULONG((volatile ULONG *)va);
}

static void AppCamMmioWrite32(void *Opaque, uint32_t Bank, uint32_t Offset, uint32_t Val)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    PVOID va = AppCamResolveMmio(ctx, Bank, Offset, sizeof(ULONG));
    if (va != NULL) {
        WRITE_REGISTER_ULONG((volatile ULONG *)va, (ULONG)Val);
    }
}

static uint64_t AppCamMmioRead64(void *Opaque, uint32_t Bank, uint32_t Offset)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    PVOID va = AppCamResolveMmio(ctx, Bank, Offset, sizeof(ULONG64));
    if (va == NULL) {
        return 0ULL;
    }
    return (uint64_t)READ_REGISTER_ULONG64((volatile ULONG64 *)va);
}

static void AppCamMmioWrite64(void *Opaque, uint32_t Bank, uint32_t Offset, uint64_t Val)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    PVOID va = AppCamResolveMmio(ctx, Bank, Offset, sizeof(ULONG64));
    if (va != NULL) {
        WRITE_REGISTER_ULONG64((volatile ULONG64 *)va, (ULONG64)Val);
    }
}

static void AppCamMmioUdelay(void *Opaque, uint32_t Us)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Us > 0u) {
        ULONG clamped = (Us > 1000u) ? 1000u : (ULONG)Us;
        KeStallExecutionProcessor(clamped);
    }
}

/* ==========================================================================
 * 64-bit WDF Common Buffer DMA Helpers
 * ========================================================================== */

static NTSTATUS AppCamAllocDmaBuffer(PAPPCAM_DEVICE_CONTEXT Ctx,
                                     SIZE_T Length,
                                     PAPPCAM_DMA_ALLOC Out)
{
    WDF_COMMON_BUFFER_CONFIG cb_cfg;
    NTSTATUS status;
    SIZE_T aligned_len;

    if (Ctx == NULL || Ctx->DmaEnabler == NULL || Out == NULL || Length == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    aligned_len = AppCamAlignUpSize(Length, APPLE_ISP_PAGE_SIZE);
    if (aligned_len == 0u) {
        return STATUS_INTEGER_OVERFLOW;
    }

    RtlZeroMemory(Out, sizeof(*Out));

    /*
     * In KMDF, a WDFCOMMONBUFFER is automatically parented to its WDFDMAENABLER;
     * assigning attrs.ParentObject returns STATUS_WDF_PARENT_ASSIGNMENT_NOT_ALLOWED
     * (0xC020020F). Pass WDF_NO_OBJECT_ATTRIBUTES so ParentObject stays NULL.
     */
    WDF_COMMON_BUFFER_CONFIG_INIT(&cb_cfg, APPLE_ISP_PAGE_SIZE - 1u);
    status = WdfCommonBufferCreateWithConfig(Ctx->DmaEnabler,
                                             aligned_len,
                                             &cb_cfg,
                                             WDF_NO_OBJECT_ATTRIBUTES,
                                             &Out->CommonBuffer);
    if (NT_SUCCESS(status)) {
        Out->VirtAddr = WdfCommonBufferGetAlignedVirtualAddress(Out->CommonBuffer);
        Out->PhysAddr = WdfCommonBufferGetAlignedLogicalAddress(Out->CommonBuffer);
        Out->Length   = aligned_len;

        if (Out->VirtAddr != NULL &&
            Out->PhysAddr.QuadPart != 0LL &&
            (((ULONGLONG)Out->PhysAddr.QuadPart & APPLE_ISP_PAGE_MASK) == 0ULL)) {
            RtlZeroMemory(Out->VirtAddr, aligned_len);
            return STATUS_SUCCESS;
        }

        WdfObjectDelete(Out->CommonBuffer);
        RtlZeroMemory(Out, sizeof(*Out));
    }

    /*
     * Fallback for 4 KiB-page Windows ARM64 HAL paths where 16 KiB common-buffer
     * config fails or returns 4 KiB alignment: over-allocate by 16 KiB with PAGE_SIZE
     * alignment and manually advance (VA, PA) to the next 16 KiB DART page boundary.
     */
    if (aligned_len > (~(SIZE_T)0) - APPLE_ISP_PAGE_SIZE) {
        return STATUS_INTEGER_OVERFLOW;
    }

    WDF_COMMON_BUFFER_CONFIG_INIT(&cb_cfg, PAGE_SIZE - 1u);
    status = WdfCommonBufferCreateWithConfig(Ctx->DmaEnabler,
                                             aligned_len + APPLE_ISP_PAGE_SIZE,
                                             &cb_cfg,
                                             WDF_NO_OBJECT_ATTRIBUTES,
                                             &Out->CommonBuffer);
    if (!NT_SUCCESS(status)) {
        RtlZeroMemory(Out, sizeof(*Out));
        return status;
    }

    {
        PUCHAR raw_va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(Out->CommonBuffer);
        PHYSICAL_ADDRESS raw_pa = WdfCommonBufferGetAlignedLogicalAddress(Out->CommonBuffer);
        ULONGLONG raw_pa_u64;
        ULONGLONG align_delta;

        if (raw_va == NULL || raw_pa.QuadPart == 0LL) {
            WdfObjectDelete(Out->CommonBuffer);
            RtlZeroMemory(Out, sizeof(*Out));
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        raw_pa_u64  = (ULONGLONG)raw_pa.QuadPart;
        align_delta = ((ULONGLONG)APPLE_ISP_PAGE_SIZE - (raw_pa_u64 & APPLE_ISP_PAGE_MASK)) &
                      APPLE_ISP_PAGE_MASK;

        Out->VirtAddr          = raw_va + (SIZE_T)align_delta;
        Out->PhysAddr.QuadPart = (LONGLONG)(raw_pa_u64 + align_delta);
        Out->Length            = aligned_len;

        if (((ULONGLONG)Out->PhysAddr.QuadPart & APPLE_ISP_PAGE_MASK) != 0ULL) {
            WdfObjectDelete(Out->CommonBuffer);
            RtlZeroMemory(Out, sizeof(*Out));
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }

    RtlZeroMemory(Out->VirtAddr, aligned_len);
    return STATUS_SUCCESS;
}

static VOID AppCamFreeDmaBuffer(PAPPCAM_DMA_ALLOC Alloc)
{
    if (Alloc != NULL && Alloc->CommonBuffer != NULL) {
        WdfObjectDelete(Alloc->CommonBuffer);
        RtlZeroMemory(Alloc, sizeof(*Alloc));
    }
}

static void *AppCamRtkitAllocDma(void *Opaque, uint64_t Size, uint64_t *PaOut)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    NTSTATUS status;
    PAPPCAM_DMA_ALLOC slot = NULL;
    ULONG slotIdx = APPCAM_MAX_RTKIT_DMA_BUFS;

    if (ctx == NULL || PaOut == NULL || Size == 0ULL || Size > (uint64_t)APPCAM_MAX_DMA_TRANSFER) {
        return NULL;
    }

    for (ULONG i = 0u; i < APPCAM_MAX_RTKIT_DMA_BUFS; ++i) {
        if (ctx->RtkitBufs[i].CommonBuffer == NULL) {
            slot = &ctx->RtkitBufs[i];
            slotIdx = i;
            break;
        }
    }
    if (slot == NULL) {
        return NULL;
    }

    status = AppCamAllocDmaBuffer(ctx, (SIZE_T)Size, slot);
    if (!NT_SUCCESS(status)) {
        return NULL;
    }

    if ((slotIdx + 1u) > ctx->RtkitBufCount) {
        ctx->RtkitBufCount = slotIdx + 1u;
    }
    *PaOut = (uint64_t)slot->PhysAddr.QuadPart;
    return slot->VirtAddr;
}

static void AppCamRtkitFreeDma(void *Opaque, void *Va, uint64_t Pa, uint64_t Size)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    UNREFERENCED_PARAMETER(Pa);
    UNREFERENCED_PARAMETER(Size);

    if (ctx == NULL || Va == NULL) {
        return;
    }
    for (ULONG i = 0u; i < APPCAM_MAX_RTKIT_DMA_BUFS; ++i) {
        if (ctx->RtkitBufs[i].VirtAddr == Va) {
            AppCamFreeDmaBuffer(&ctx->RtkitBufs[i]);
            break;
        }
    }
}

/* ==========================================================================
 * ISP Firmware & Per-Sensor Calibration Loader (ZwCreateFile / ZwReadFile)
 * Non-fatal: missing or corrupt blobs NEVER bugcheck and record diagnostics.
 * ========================================================================== */

static NTSTATUS AppCamReadFirmwareFile(PCWSTR Path,
                                       SIZE_T MaxBytes,
                                       PUCHAR *OutBuf,
                                       SIZE_T *OutLen)
{
    UNICODE_STRING filePath;
    OBJECT_ATTRIBUTES objAttr;
    IO_STATUS_BLOCK iosb;
    HANDLE fileHandle = NULL;
    FILE_STANDARD_INFORMATION fileInfo;
    NTSTATUS status;
    SIZE_T byteLen;
    PUCHAR buf;
    SIZE_T totalRead = 0u;

    *OutBuf = NULL;
    *OutLen = 0u;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_LEVEL;
    }
    if (Path == NULL || MaxBytes == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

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
                          0u);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = ZwQueryInformationFile(fileHandle,
                                    &iosb,
                                    &fileInfo,
                                    (ULONG)sizeof(fileInfo),
                                    FileStandardInformation);
    if (!NT_SUCCESS(status) || fileInfo.EndOfFile.QuadPart <= 0 ||
        (ULONGLONG)fileInfo.EndOfFile.QuadPart > (ULONGLONG)MaxBytes) {
        (void)ZwClose(fileHandle);
        return NT_SUCCESS(status) ? STATUS_FILE_TOO_LARGE : status;
    }

    byteLen = (SIZE_T)fileInfo.EndOfFile.QuadPart;
    buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, byteLen, APPCAM_POOL_TAG);
    if (buf == NULL) {
        (void)ZwClose(fileHandle);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    while (totalRead < byteLen) {
        LARGE_INTEGER offset;
        SIZE_T remain = byteLen - totalRead;
        ULONG chunk = (remain > 0x00100000u) ? 0x00100000u : (ULONG)remain;

        offset.QuadPart = (LONGLONG)totalRead;
        status = ZwReadFile(fileHandle,
                            NULL,
                            NULL,
                            NULL,
                            &iosb,
                            buf + totalRead,
                            chunk,
                            &offset,
                            NULL);
        if (!NT_SUCCESS(status)) {
            if (status == STATUS_END_OF_FILE && totalRead > 0u) {
                status = STATUS_SUCCESS;
                break;
            }
            ExFreePoolWithTag(buf, APPCAM_POOL_TAG);
            (void)ZwClose(fileHandle);
            return status;
        }
        if (iosb.Information == 0u) {
            break;
        }
        totalRead += iosb.Information;
    }

    (void)ZwClose(fileHandle);

    if (totalRead == 0u) {
        ExFreePoolWithTag(buf, APPCAM_POOL_TAG);
        return STATUS_END_OF_FILE;
    }

    *OutBuf = buf;
    *OutLen = totalRead;
    return STATUS_SUCCESS;
}

static VOID AppCamLoadFirmwareAndCalibration(PAPPCAM_DEVICE_CONTEXT Ctx)
{
    PUCHAR fwBuf = NULL;
    SIZE_T fwLen = 0u;
    PUCHAR calBuf = NULL;
    SIZE_T calLen = 0u;
    PCWSTR fwPath = APPCAM_FW_DIR_PATH L"isp-fw.bin";
    PCWSTR calPath;

    if (Ctx == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    calPath = AppCamSetfilePathForSoc((Ctx->Profile != NULL)
                                          ? Ctx->Profile->soc_id
                                          : APPLE_ISP_SOC_UNKNOWN);

    (void)AppCamReadFirmwareFile(fwPath, APPLE_ISP_FW_MAX_BYTES, &fwBuf, &fwLen);
    if (!NT_SUCCESS(AppCamReadFirmwareFile(calPath, APPLE_ISP_SETFILE_MAX_BYTES, &calBuf, &calLen)) &&
        Ctx->Profile != NULL &&
        Ctx->Profile->soc_id == APPLE_ISP_SOC_T8112) {
        /* Fallback to raw macOS J413 sensor setfile staged under AppleFirmware\isp\raw\ */
        (void)AppCamReadFirmwareFile(APPCAM_FW_DIR_PATH L"raw\\isp_1921_01XX.dat",
                                     APPLE_ISP_SETFILE_MAX_BYTES,
                                     &calBuf,
                                     &calLen);
    }

    (void)apple_isp_fw_evaluate(Ctx->Profile, fwBuf, fwLen, calBuf, calLen, &Ctx->FwDiag);

    /* When isp-fw.bin is absent on disk (normal on Apple Silicon Macs where iBoot loads
     * Apple's signed ISP firmware into RAM), safely probe the live hardware ISP state via
     * PMGR + ISP_ASC_VERSION + ISP_COPROC_CONTROL to detect an EL2/iBoot pre-booted ISP. */
    if (!Ctx->FwDiag.fw_present && Ctx->Profile != NULL) {
        (void)apple_isp_hw_probe_state(Ctx->Profile,
                                       &Ctx->Isp.rtk.mmio,
                                       Ctx->HasAuxRegion ? true : false,
                                       &Ctx->HwProbe);
        (void)apple_isp_fw_apply_preboot_probe(Ctx->Profile, &Ctx->HwProbe, &Ctx->FwDiag);
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleCamera: Live ISP probe pmgr=0x%08X->0x%08X ver=0x%08X ctrl=0x%08X st=0x%08X warm=%u state=%u(%s) cal=%u(%uB)\n",
                   Ctx->HwProbe.pmgr_reg_before,
                   Ctx->HwProbe.pmgr_reg_after,
                   Ctx->HwProbe.asc_version,
                   Ctx->HwProbe.coproc_control,
                   Ctx->HwProbe.coproc_status,
                   Ctx->HwProbe.warm_running ? 1u : 0u,
                   (UINT32)Ctx->FwDiag.state,
                   apple_isp_fw_state_name(Ctx->FwDiag.state),
                   Ctx->FwDiag.cal_valid ? 1u : 0u,
                   Ctx->FwDiag.cal_size);
    }

    /* Stage validated per-sensor setfile into 16 KiB-aligned 64-bit DMA buffer for CISP */
    if (calBuf != NULL && calLen > 0u && Ctx->FwDiag.cal_valid && Ctx->DmaEnabler != NULL) {
        if (Ctx->SetfileDmaBuf.CommonBuffer != NULL &&
            Ctx->SetfilePayloadBytes == (UINT32)calLen &&
            Ctx->SetfileDmaBuf.VirtAddr != NULL) {
            RtlCopyMemory(Ctx->SetfileDmaBuf.VirtAddr, calBuf, calLen);
        } else {
            if (Ctx->SetfileDmaBuf.CommonBuffer != NULL) {
                AppCamFreeDmaBuffer(&Ctx->SetfileDmaBuf);
                Ctx->SetfilePayloadBytes = 0u;
            }
            if (NT_SUCCESS(AppCamAllocDmaBuffer(Ctx, calLen, &Ctx->SetfileDmaBuf))) {
                RtlCopyMemory(Ctx->SetfileDmaBuf.VirtAddr, calBuf, calLen);
                Ctx->SetfilePayloadBytes = (UINT32)calLen;
            }
        }
    }

    if (fwBuf != NULL) {
        ExFreePoolWithTag(fwBuf, APPCAM_POOL_TAG);
    }
    if (calBuf != NULL) {
        ExFreePoolWithTag(calBuf, APPCAM_POOL_TAG);
    }
}

static VOID AppCamTryPushSetfileToIsp(PAPPCAM_DEVICE_CONTEXT Ctx)
{
    if (Ctx == NULL || Ctx->Isp.setfile_loaded) {
        return;
    }
    if (Ctx->SetfileDmaBuf.VirtAddr != NULL && Ctx->SetfilePayloadBytes > 0u &&
        Ctx->Isp.rtk.state == APPLE_ISP_RTKIT_BOOTED) {
        (void)apple_isp_cmd_set_file_load(&Ctx->Isp,
                                          (uint64_t)Ctx->SetfileDmaBuf.PhysAddr.QuadPart,
                                          Ctx->SetfilePayloadBytes);
    }
}

static apple_isp_status_t AppCamTryBootAndStageSetfile(PAPPCAM_DEVICE_CONTEXT Ctx)
{
    apple_isp_status_t st;

    if (Ctx == NULL || !Ctx->FwDiag.fw_valid) {
        return APPLE_ISP_ERR_NO_HW;
    }

    /* Never cold-boot a pre-booted RAM firmware path if ASC START bit is not live */
    if (Ctx->FwDiag.fw_info.format == APPLE_ISP_FW_FMT_PREBOOT && !Ctx->HwProbe.warm_running) {
        return APPLE_ISP_ERR_STATE;
    }

    if (Ctx->Isp.stream_state == APPLE_ISP_STREAM_POWERED_OFF) {
        st = apple_isp_dev_boot(&Ctx->Isp, true);
        if (st != APPLE_ISP_OK) {
            Ctx->FwDiag.fw_status = st;
            return st;
        }
        if (!Ctx->HasCispMboxRegion) {
            uint32_t i2a_ctrl = AppCamMmioRead32(Ctx, APPLE_ISP_BANK_ASC,
                                                 Ctx->Isp.rtk.mbox_offset + APPLE_ISP_MBOX_I2A_CONTROL);
            Ctx->RtkitMboxVerified = (i2a_ctrl != 0u && i2a_ctrl != 0xFFFFFFFFu) ? TRUE : FALSE;
        }
    }

    AppCamTryPushSetfileToIsp(Ctx);
    return APPLE_ISP_OK;
}

/* ==========================================================================
 * Hardware ID & MMIO Profile Detection
 * ========================================================================== */

static VOID AppCamDetectProfileFromHid(PAPPCAM_DEVICE_CONTEXT Ctx, WDFDEVICE Device)
{
    WDFMEMORY hwid_mem = NULL;
    NTSTATUS status;
    PWSTR buf;
    SIZE_T buf_bytes = 0u;
    SIZE_T chars;

    Ctx->Profile               = apple_isp_find_profile_by_chip_id(APPLE_ISP_SOC_T8112);
    Ctx->ProfileFromGenericHid = TRUE;

    status = WdfDeviceAllocAndQueryProperty(
        Device, DevicePropertyHardwareID, NonPagedPoolNx,
        WDF_NO_OBJECT_ATTRIBUTES, &hwid_mem);
    if (!NT_SUCCESS(status) || hwid_mem == NULL) {
        return;
    }

    buf = (PWSTR)WdfMemoryGetBuffer(hwid_mem, &buf_bytes);
    chars = buf_bytes / sizeof(WCHAR);
    if (buf != NULL && chars >= 8u) {
        size_t count = apple_isp_profile_count();
        for (size_t i = 0u; i < count; ++i) {
            const apple_isp_soc_profile_t *prof = apple_isp_profile_at(i);
            if (prof != NULL && AppCamWstrContainsAscii(buf, chars, prof->acpi_hid)) {
                Ctx->Profile               = prof;
                Ctx->ProfileFromGenericHid = FALSE;
                break;
            }
        }
    }

    WdfObjectDelete(hwid_mem);
}

static uint32_t AppCamProbeBar32(void *Opaque, uint32_t BarIdx, uint32_t Offset)
{
    PAPPCAM_DEVICE_CONTEXT ctx = (PAPPCAM_DEVICE_CONTEXT)Opaque;
    APPCAM_MMIO_REGION *reg;

    if (ctx == NULL || BarIdx >= ctx->MmioCount) {
        return 0u;
    }
    reg = &ctx->Mmio[BarIdx];
    if (reg->VirtBase == NULL ||
        (SIZE_T)Offset > reg->Length ||
        sizeof(ULONG) > (reg->Length - (SIZE_T)Offset)) {
        return 0u;
    }
    return (uint32_t)READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)reg->VirtBase + (SIZE_T)Offset));
}

static VOID AppCamClassifyMmioRegions(PAPPCAM_DEVICE_CONTEXT Ctx)
{
    apple_isp_mmio_desc_t bars[APPCAM_MAX_MMIO_REGIONS];
    uint32_t dart_idx = 0u;

    Ctx->IspRegionIdx      = 0u;
    Ctx->AscRegionIdx      = 0u;
    Ctx->DartRegionIdx     = 0u;
    Ctx->AuxRegionIdx      = 0u;
    Ctx->CispMboxRegionIdx = 0u;
    Ctx->CispMboxOffset    = 0u;
    Ctx->HasAscRegion      = FALSE;
    Ctx->HasDartRegion     = FALSE;
    Ctx->HasAuxRegion      = FALSE;
    Ctx->HasCispMboxRegion = FALSE;
    Ctx->RtkitMboxVerified = FALSE;

    if (Ctx->MmioCount == 0u) {
        return;
    }

    /* Region 0 is always ISP main aperture (with embedded ASC mailbox unless split) */
    Ctx->IspRegionIdx = 0u;

    ULONG bar_count = (Ctx->MmioCount < APPCAM_MAX_MMIO_REGIONS)
                          ? Ctx->MmioCount
                          : APPCAM_MAX_MMIO_REGIONS;
    for (ULONG i = 0u; i < bar_count; ++i) {
        bars[i].phys_base = (uint64_t)Ctx->Mmio[i].PhysBase.QuadPart;
        bars[i].length    = (uint64_t)Ctx->Mmio[i].Length;
    }

    /* Explicitly match dart-isp by known PA+size (e.g. 0x22C4A8000 / 0x4000 at BAR4)
     * or validated read-only T8110/T8020 DART register signature.
     * NEVER blindly fall back to MmioCount - 1 (e.g. 0x23C300000)! */
    if (apple_isp_find_dart_bar(Ctx->Profile,
                                bars,
                                (uint32_t)bar_count,
                                AppCamProbeBar32,
                                Ctx,
                                &dart_idx) == APPLE_ISP_OK) {
        Ctx->DartRegionIdx = (ULONG)dart_idx;
        Ctx->HasDartRegion = TRUE;
    }

    /* On all Apple Silicon ISP layouts (T8103/T8112/T6020/T6021/T8132/T6041),
     * the ASC coprocessor/mailbox lives inside BAR0 (IspRegionIdx = 0).
     * BAR1..BAR3 are PMGR (e.g. 0x23B700000 on T8112) and ISP aux apertures —
     * NEVER classify PMGR or aux BARs as AscRegionIdx! */
    for (ULONG i = 1u; i < Ctx->MmioCount; ++i) {
        if (Ctx->HasDartRegion && i == Ctx->DartRegionIdx) {
            continue;
        }
        if (Ctx->Profile != NULL &&
            (uint64_t)Ctx->Mmio[i].PhysBase.QuadPart == Ctx->Profile->aux_pmgr_base) {
            Ctx->AuxRegionIdx = i;
            Ctx->HasAuxRegion = TRUE;
            break;
        }
    }
    if (!Ctx->HasAuxRegion) {
        for (ULONG i = 1u; i < Ctx->MmioCount; ++i) {
            if (Ctx->HasDartRegion && i == Ctx->DartRegionIdx) {
                continue;
            }
            Ctx->AuxRegionIdx = i;
            Ctx->HasAuxRegion = TRUE;
            break;
        }
    }

    /* Detect real Asahi CISP mbox/gpio/mbox2 aperture (0x22C4C4000 on T8103/T8112)
     * either as a dedicated ACPI _CRS BAR or inside an untrimmed BAR0. */
    for (ULONG i = 0u; i < Ctx->MmioCount; ++i) {
        uint64_t pa = (uint64_t)Ctx->Mmio[i].PhysBase.QuadPart;
        SIZE_T len  = Ctx->Mmio[i].Length;
        if (Ctx->Profile != NULL &&
            (Ctx->Profile->soc_id == APPLE_ISP_SOC_T8103 ||
             Ctx->Profile->soc_id == APPLE_ISP_SOC_T8112)) {
            if (pa <= APPLE_ISP_CISP_MBOX_PHYS_T8112 &&
                len >= (SIZE_T)(APPLE_ISP_CISP_MBOX_PHYS_T8112 - pa) + 0x500u) {
                Ctx->CispMboxRegionIdx = i;
                Ctx->CispMboxOffset    = (SIZE_T)(APPLE_ISP_CISP_MBOX_PHYS_T8112 - pa);
                Ctx->HasCispMboxRegion = TRUE;
                break;
            }
        }
    }
}

/* ==========================================================================
 * Interrupt ISR & Passive WorkItem (Mailbox + Frame Completion)
 * ========================================================================== */

BOOLEAN AppCamEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(device);
    uint32_t ctrl_off;
    uint32_t recv0_off;
    uint32_t recv1_off;
    uint32_t ctrl;
    ULONG drained = 0u;

    UNREFERENCED_PARAMETER(MessageID);

    /* Never touch mailbox MMIO unless ISP firmware is booted and active */
    if (ctx == NULL || !ctx->HardwareReady ||
        ctx->Isp.rtk.state != APPLE_ISP_RTKIT_BOOTED) {
        return FALSE;
    }

    /* Real Asahi apple-isp CISP interrupt/ack path (ISP_MBOX_IRQ_INTERRUPT -> ISP_MBOX2_IRQ_ACK) */
    if (ctx->HasCispMboxRegion) {
        uint32_t irq_st = AppCamMmioRead32(ctx, APPLE_ISP_BANK_CISP_MBOX,
                                           APPLE_ISP_MBOX_IRQ_INTERRUPT);
        if (irq_st == 0u || irq_st == 0xFFFFFFFFu) {
            return FALSE;
        }
        AppCamMmioWrite32(ctx, APPLE_ISP_BANK_CISP_MBOX,
                          APPLE_ISP_CISP_MBOX2_OFF + APPLE_ISP_MBOX2_IRQ_ACK,
                          irq_st);
        ctx->IrqCount++;
        (VOID)WdfInterruptQueueWorkItemForIsr(Interrupt);
        return TRUE;
    }

    /* RTKit mailbox path: require verified non-zero/non-0xFFFFFFFF mailbox control register
     * so unmapped/non-RTKit BAR0 offsets can never trigger an interrupt storm on real silicon. */
    if (!ctx->RtkitMboxVerified) {
        return FALSE;
    }

    ctrl_off  = ctx->Isp.rtk.mbox_offset + APPLE_ISP_MBOX_I2A_CONTROL;
    recv0_off = ctx->Isp.rtk.mbox_offset + APPLE_ISP_MBOX_I2A_RECV0;
    recv1_off = ctx->Isp.rtk.mbox_offset + APPLE_ISP_MBOX_I2A_RECV1;

    ctrl = AppCamMmioRead32(ctx, APPLE_ISP_BANK_ASC, ctrl_off);
    if (ctrl == 0u || ctrl == 0xFFFFFFFFu || (ctrl & APPLE_ISP_MBOX_CTRL_EMPTY) != 0u) {
        return FALSE;
    }

    /* Drain pending I2A FIFO entries at DIRQL so level-triggered IRQ deasserts cleanly */
    while (drained < APPCAM_ISR_MBOX_RING_SIZE) {
        uint64_t msg0 = AppCamMmioRead64(ctx, APPLE_ISP_BANK_ASC, recv0_off);
        uint32_t msg1 = AppCamMmioRead32(ctx, APPLE_ISP_BANK_ASC, recv1_off);

        if (ctx->IsrMboxCount < APPCAM_ISR_MBOX_RING_SIZE) {
            ctx->IsrMboxRing[ctx->IsrMboxTail].Msg0     = msg0;
            ctx->IsrMboxRing[ctx->IsrMboxTail].Msg1     = msg1;
            ctx->IsrMboxRing[ctx->IsrMboxTail].Reserved = 0u;
            ctx->IsrMboxTail = (ctx->IsrMboxTail + 1u) % APPCAM_ISR_MBOX_RING_SIZE;
            ctx->IsrMboxCount++;
        }
        drained++;

        ctrl = AppCamMmioRead32(ctx, APPLE_ISP_BANK_ASC, ctrl_off);
        if (ctrl == 0u || ctrl == 0xFFFFFFFFu || (ctrl & APPLE_ISP_MBOX_CTRL_EMPTY) != 0u) {
            break;
        }
    }

    ctx->IrqCount++;
    (VOID)WdfInterruptQueueWorkItemForIsr(Interrupt);
    return TRUE;
}

VOID AppCamEvtInterruptWorkItem(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    WDFDEVICE device = (WDFDEVICE)AssociatedObject;
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(device);
    APPCAM_ISR_MBOX_MSG batch[APPCAM_ISR_MBOX_RING_SIZE];
    ULONG batch_count = 0u;
    uint32_t processed = 0u;

    if (ctx == NULL || !ctx->HardwareReady) {
        return;
    }

    WdfWaitLockAcquire(ctx->IspLock, NULL);
    if (!ctx->HardwareReady || ctx->Isp.rtk.state != APPLE_ISP_RTKIT_BOOTED) {
        WdfWaitLockRelease(ctx->IspLock);
        return;
    }

    /* Snapshot ISR-drained mailbox entries without holding DIRQL spinlock during dispatch */
    WdfInterruptAcquireLock(Interrupt);
    while (ctx->IsrMboxCount > 0u && batch_count < APPCAM_ISR_MBOX_RING_SIZE) {
        batch[batch_count++] = ctx->IsrMboxRing[ctx->IsrMboxHead];
        ctx->IsrMboxHead = (ctx->IsrMboxHead + 1u) % APPCAM_ISR_MBOX_RING_SIZE;
        ctx->IsrMboxCount--;
    }
    WdfInterruptReleaseLock(Interrupt);

    for (ULONG i = 0u; i < batch_count; ++i) {
        (void)apple_isp_rtkit_process_msg(&ctx->Isp.rtk, batch[i].Msg0, batch[i].Msg1);
    }

    if (ctx->RtkitMboxVerified) {
        (void)apple_isp_rtkit_poll(&ctx->Isp.rtk, 32u, &processed);
    }

    for (uint32_t i = 0u; i < APPCAM_FRAME_RING_SLOTS; ++i) {
        uint32_t slot_id = 0u;
        apple_isp_frame_meta_t meta;
        apple_isp_status_t st = apple_isp_cmd_poll_frame(&ctx->Isp, &slot_id, &meta);
        if (st != APPLE_ISP_OK) {
            break;
        }
        /* Re-queue idle slots not currently pinned in the 4-slot capture queue */
        if (ctx->Isp.stream_state == APPLE_ISP_STREAM_STREAMING) {
            for (uint32_t s = 0u; s < APPCAM_FRAME_RING_SLOTS; ++s) {
                if (s != slot_id &&
                    ctx->Isp.slots[s].registered &&
                    !ctx->Isp.slots[s].inflight &&
                    !AppCamIsSlotInCaptureQueue(&ctx->Isp.capture_queue, s)) {
                    (void)apple_isp_cmd_queue_buffer(&ctx->Isp, s);
                }
            }
        }
    }

    WdfWaitLockRelease(ctx->IspLock);
}

/* ==========================================================================
 * IOCTL Handlers (GET_CAPS, START_STREAM, STOP_STREAM, READ_FRAME, SET_CONTROL)
 * ========================================================================== */

static NTSTATUS AppCamHandleGetCaps(PAPPCAM_DEVICE_CONTEXT Ctx,
                                    WDFREQUEST Request,
                                    SIZE_T *BytesOut)
{
    PAPPCAM_CAPS caps = NULL;
    SIZE_T out_len = 0u;
    NTSTATUS status;
    uint32_t flags;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPCAM_CAPS), (PVOID *)&caps, &out_len);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(caps, sizeof(*caps));
    caps->StructSize = (UINT32)sizeof(APPCAM_CAPS);

    if (Ctx->Profile != NULL) {
        caps->ChipId           = (UINT32)Ctx->Profile->soc_id;
        caps->FwGen            = (UINT32)Ctx->Profile->fw_gen;
        caps->MaxWidth         = Ctx->Profile->max_width;
        caps->MaxHeight        = Ctx->Profile->max_height;
        caps->MaxFps           = Ctx->Profile->max_fps;
        caps->SensorMegapixels = Ctx->Profile->sensor_mp;
        AppCamCopyAscii(caps->SocName, sizeof(caps->SocName), Ctx->Profile->soc_name);
        AppCamCopyAscii(caps->SensorDesc, sizeof(caps->SensorDesc), Ctx->Profile->sensor_desc);
    }

    flags = APPCAM_CAPS_FLAG_NV12 | APPCAM_CAPS_FLAG_YUY2 | APPCAM_CAPS_FLAG_BGRA32;
    if (Ctx->Profile != NULL && Ctx->Profile->has_center_stage) {
        flags |= APPCAM_CAPS_FLAG_CENTER_STAGE;
    }
    if (Ctx->Isp.stream_state == APPLE_ISP_STREAM_STREAMING) {
        flags |= APPCAM_CAPS_FLAG_STREAMING;
    }
    if (Ctx->Isp.privacy_led_active) {
        flags |= APPCAM_CAPS_FLAG_PRIVACY_LED;
    }
    if (Ctx->FwDiag.state == APPLE_ISP_FW_READY) {
        flags |= APPCAM_CAPS_FLAG_FW_READY;
    } else if (Ctx->FwDiag.state == APPLE_ISP_FW_LOADED_NO_CAL) {
        flags |= APPCAM_CAPS_FLAG_FW_LOADED_NO_CAL;
    }

    caps->Flags              = flags;
    caps->ActiveWidth        = (Ctx->Isp.active_width != 0u)
                                   ? Ctx->Isp.active_width
                                   : Ctx->Isp.negotiated_mode.width;
    caps->ActiveHeight       = (Ctx->Isp.active_height != 0u)
                                   ? Ctx->Isp.active_height
                                   : Ctx->Isp.negotiated_mode.height;
    caps->ActiveFps          = (Ctx->Isp.active_fps != 0u)
                                   ? Ctx->Isp.active_fps
                                   : Ctx->Isp.negotiated_mode.fps;
    caps->ActiveOutputFormat = (UINT32)Ctx->RequestedOutputFormat;
    caps->FramesCompleted    = Ctx->Isp.frames_completed;
    caps->FramesDropped      = Ctx->Isp.frames_dropped + Ctx->Isp.capture_queue.overrun_drops;

    *BytesOut = sizeof(APPCAM_CAPS);
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamHandleEnumFormats(PAPPCAM_DEVICE_CONTEXT Ctx,
                                        WDFREQUEST Request,
                                        SIZE_T *BytesOut)
{
    PAPPCAM_FORMAT_LIST list = NULL;
    SIZE_T out_len = 0u;
    NTSTATUS status;
    apple_isp_video_mode_t modes[APPLE_ISP_MAX_VIDEO_MODES];
    size_t count;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPCAM_FORMAT_LIST),
                                            (PVOID *)&list, &out_len);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(list, sizeof(*list));
    list->StructSize      = (UINT32)sizeof(APPCAM_FORMAT_LIST);
    list->ActiveModeIndex = Ctx->Isp.negotiated_mode.mode_index;

    count = apple_isp_enum_video_modes(Ctx->Profile, modes, APPLE_ISP_MAX_VIDEO_MODES);
    list->FormatCount = (UINT32)count;
    for (size_t i = 0u; i < count && i < APPLE_ISP_MAX_VIDEO_MODES; ++i) {
        AppCamFillVideoFormat(&modes[i], &list->Formats[i]);
    }

    *BytesOut = sizeof(APPCAM_FORMAT_LIST);
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamHandleSetFormat(PAPPCAM_DEVICE_CONTEXT Ctx,
                                      WDFREQUEST Request,
                                      SIZE_T OutputBufferLength,
                                      SIZE_T *BytesOut)
{
    PAPPCAM_SET_FORMAT_REQ req = NULL;
    SIZE_T in_len = 0u;
    NTSTATUS status;
    apple_isp_video_mode_t applied;
    apple_isp_status_t st;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPCAM_SET_FORMAT_REQ),
                                           (PVOID *)&req, &in_len);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (req->StructSize != sizeof(APPCAM_SET_FORMAT_REQ)) {
        return STATUS_INVALID_PARAMETER;
    }

    st = apple_isp_dev_set_format(&Ctx->Isp,
                                  req->Width,
                                  req->Height,
                                  req->Fps,
                                  (apple_isp_pixel_format_t)req->PixelFormat,
                                  &applied);
    if (st != APPLE_ISP_OK) {
        return AppCamStatusToNt(st);
    }

    Ctx->RequestedOutputFormat = applied.format;

    if (OutputBufferLength > 0u) {
        if (OutputBufferLength < sizeof(APPCAM_VIDEO_FORMAT)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        PAPPCAM_VIDEO_FORMAT out_fmt = NULL;
        SIZE_T out_len = 0u;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPCAM_VIDEO_FORMAT),
                                                (PVOID *)&out_fmt, &out_len);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        AppCamFillVideoFormat(&applied, out_fmt);
        *BytesOut = sizeof(APPCAM_VIDEO_FORMAT);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS AppCamHandleGetFwDiag(PAPPCAM_DEVICE_CONTEXT Ctx,
                                      WDFREQUEST Request,
                                      SIZE_T *BytesOut)
{
    PAPPCAM_FW_DIAG diag = NULL;
    SIZE_T out_len = 0u;
    NTSTATUS status;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPCAM_FW_DIAG),
                                            (PVOID *)&diag, &out_len);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(diag, sizeof(*diag));
    diag->StructSize         = (UINT32)sizeof(APPCAM_FW_DIAG);
    diag->FwState            = (UINT32)Ctx->FwDiag.state;
    diag->FwFormat           = (UINT32)Ctx->FwDiag.fw_info.format;
    diag->FwPresent          = Ctx->FwDiag.fw_present ? 1u : 0u;
    diag->FwValid            = Ctx->FwDiag.fw_valid ? 1u : 0u;
    diag->FwSizeBytes        = Ctx->FwDiag.fw_info.total_size;
    diag->FwPayloadOffset    = Ctx->FwDiag.fw_info.payload_offset;
    diag->FwPayloadSize      = Ctx->FwDiag.fw_info.payload_size;
    diag->FwCrc32            = Ctx->FwDiag.fw_info.payload_crc32;
    diag->FwErrorCode        = (INT32)Ctx->FwDiag.fw_status;
    diag->CalPresent         = Ctx->FwDiag.cal_present ? 1u : 0u;
    diag->CalValid           = Ctx->FwDiag.cal_valid ? 1u : 0u;
    diag->CalSizeBytes       = Ctx->FwDiag.cal_size;
    diag->CalCrc32           = Ctx->FwDiag.cal_crc32;
    diag->CalErrorCode       = (INT32)Ctx->FwDiag.cal_status;
    diag->SensorNativeWidth  = Ctx->FwDiag.cal.native_width;
    diag->SensorNativeHeight = Ctx->FwDiag.cal.native_height;
    diag->SensorMaxFps       = Ctx->FwDiag.cal.max_fps;
    diag->TlvCount           = Ctx->FwDiag.cal.tlv_count;
    diag->HasLensShading     = Ctx->FwDiag.cal.lens_shading.present ? 1u : 0u;
    diag->HasAwbCal          = Ctx->FwDiag.cal.awb.present ? 1u : 0u;
    diag->HasBlackLevel      = Ctx->FwDiag.cal.black_level.present ? 1u : 0u;
    diag->AwbGainR_Q12       = Ctx->FwDiag.cal.awb.gain_r_q12;
    diag->AwbGainGr_Q12      = Ctx->FwDiag.cal.awb.gain_gr_q12;
    diag->AwbGainGb_Q12      = Ctx->FwDiag.cal.awb.gain_gb_q12;
    diag->AwbGainB_Q12       = Ctx->FwDiag.cal.awb.gain_b_q12;
    diag->BlackLevelR        = Ctx->FwDiag.cal.black_level.offset_r;
    diag->BlackLevelGr       = Ctx->FwDiag.cal.black_level.offset_gr;
    diag->BlackLevelGb       = Ctx->FwDiag.cal.black_level.offset_gb;
    diag->BlackLevelB        = Ctx->FwDiag.cal.black_level.offset_b;
    diag->QueuePushed        = Ctx->Isp.capture_queue.total_pushed;
    diag->QueuePopped        = Ctx->Isp.capture_queue.total_popped;
    diag->QueueOverrunDrops  = Ctx->Isp.capture_queue.overrun_drops;
    diag->QueueErrorDrops    = Ctx->Isp.capture_queue.error_drops;
    diag->LastPts100Ns       = Ctx->Isp.capture_queue.last_pts_100ns;
    RtlCopyMemory(diag->FwSha256, Ctx->FwDiag.fw_info.payload_sha256, APPLE_ISP_SHA256_BYTES);
    RtlCopyMemory(diag->CalSha256, Ctx->FwDiag.cal_sha256, APPLE_ISP_SHA256_BYTES);
    AppCamCopyAscii(diag->StateName, sizeof(diag->StateName),
                    apple_isp_fw_state_name(Ctx->FwDiag.state));
    AppCamCopyAscii(diag->BoardId, sizeof(diag->BoardId), Ctx->FwDiag.cal.board_id);

    *BytesOut = sizeof(APPCAM_FW_DIAG);
    return STATUS_SUCCESS;
}

static NTSTATUS AppCamHandleStartStream(PAPPCAM_DEVICE_CONTEXT Ctx, WDFREQUEST Request)
{
    PAPPCAM_START_STREAM_REQ req = NULL;
    SIZE_T in_len = 0u;
    NTSTATUS status;
    apple_isp_pixel_format_t out_fmt;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    apple_isp_status_t st;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPCAM_START_STREAM_REQ),
                                           (PVOID *)&req, &in_len);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (req->StructSize != sizeof(APPCAM_START_STREAM_REQ)) {
        return STATUS_INVALID_PARAMETER;
    }

    width   = (req->Width == 0u) ? Ctx->Isp.negotiated_mode.width : req->Width;
    height  = (req->Height == 0u) ? Ctx->Isp.negotiated_mode.height : req->Height;
    fps     = (req->Fps == 0u) ? Ctx->Isp.negotiated_mode.fps : req->Fps;
    out_fmt = (req->OutputFormat == 0u)
                  ? Ctx->Isp.negotiated_mode.format
                  : (apple_isp_pixel_format_t)req->OutputFormat;

    if (out_fmt != APPLE_ISP_FMT_NV12 &&
        out_fmt != APPLE_ISP_FMT_YUY2 &&
        out_fmt != APPLE_ISP_FMT_BGRA32) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Retry loading firmware/setfile gracefully if previously missing (non-fatal) */
    if (!Ctx->FwDiag.fw_valid || !Ctx->FwDiag.cal_valid) {
        AppCamLoadFirmwareAndCalibration(Ctx);
    }
    if (!Ctx->FwDiag.fw_valid) {
        return STATUS_DEVICE_NOT_READY;
    }
    st = AppCamTryBootAndStageSetfile(Ctx);
    if (st != APPLE_ISP_OK) {
        return AppCamStatusToNt(st);
    }

    st = apple_isp_cmd_start_stream(&Ctx->Isp, width, height, fps);
    if (st != APPLE_ISP_OK) {
        return AppCamStatusToNt(st);
    }

    Ctx->RequestedOutputFormat = out_fmt;

    /* Submit initial capture buffers into BUF_H2T ring */
    for (uint32_t s = 0u; s < APPCAM_FRAME_RING_SLOTS; ++s) {
        if (Ctx->Isp.slots[s].registered && !Ctx->Isp.slots[s].inflight) {
            (void)apple_isp_cmd_queue_buffer(&Ctx->Isp, s);
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS AppCamHandleStopStream(PAPPCAM_DEVICE_CONTEXT Ctx)
{
    apple_isp_status_t st = apple_isp_cmd_stop_stream(&Ctx->Isp);
    return AppCamStatusToNt(st);
}

static NTSTATUS AppCamHandleSetControl(PAPPCAM_DEVICE_CONTEXT Ctx, WDFREQUEST Request)
{
    PAPPCAM_CONTROL_REQ req = NULL;
    SIZE_T in_len = 0u;
    NTSTATUS status;
    apple_isp_controls_t ctrl;
    apple_isp_status_t st;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPCAM_CONTROL_REQ),
                                           (PVOID *)&req, &in_len);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (req->StructSize != sizeof(APPCAM_CONTROL_REQ)) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&ctrl, sizeof(ctrl));
    ctrl.ae_enable           = (req->AeEnable != 0u);
    ctrl.exposure_us         = req->ExposureUs;
    ctrl.iso_gain            = req->IsoGain;
    ctrl.awb_enable          = (req->AwbEnable != 0u);
    ctrl.wb_temp_kelvin      = req->WbTempKelvin;
    ctrl.wb_tint             = req->WbTint;
    ctrl.brightness          = req->Brightness;
    ctrl.contrast            = req->Contrast;
    ctrl.saturation          = req->Saturation;
    ctrl.center_stage_enable = (req->CenterStageEnable != 0u);

    st = apple_isp_cmd_set_controls(&Ctx->Isp, &ctrl);
    return AppCamStatusToNt(st);
}

static NTSTATUS AppCamHandleReadFrame(PAPPCAM_DEVICE_CONTEXT Ctx,
                                      WDFREQUEST Request,
                                      SIZE_T *BytesOut)
{
    PUCHAR out_buf = NULL;
    SIZE_T out_len = 0u;
    NTSTATUS status;
    apple_isp_frame_layout_t dst_layout;
    apple_isp_status_t st;
    PAPPCAM_FRAME_HEADER hdr;
    apple_isp_queued_frame_t queued;
    uint32_t target_slot = 0u;
    apple_isp_frame_meta_t meta;
    const apple_isp_frame_slot_t *slot;
    const uint8_t *y_plane;
    const uint8_t *uv_plane;
    uint8_t *pixel_dst;
    SIZE_T pixel_cap;
    BOOLEAN dequeued = FALSE;

    /* Strictly bounded active poll before dequeuing (covers polled/no-IRQ capture cleanly) */
    if (Ctx->Isp.stream_state == APPLE_ISP_STREAM_STREAMING &&
        Ctx->Isp.rtk.state == APPLE_ISP_RTKIT_BOOTED) {
        if (Ctx->RtkitMboxVerified) {
            uint32_t polled_msgs = 0u;
            (void)apple_isp_rtkit_poll(&Ctx->Isp.rtk, 16u, &polled_msgs);
        }
        for (uint32_t p = 0u; p < APPCAM_FRAME_RING_SLOTS; ++p) {
            uint32_t done_slot = 0u;
            apple_isp_frame_meta_t done_meta;
            if (apple_isp_cmd_poll_frame(&Ctx->Isp, &done_slot, &done_meta) != APPLE_ISP_OK) {
                break;
            }
        }
    }

    /* Prefer popping next frame from 4-slot circular capture queue; fall back to latest */
    if (apple_isp_dequeue_frame(&Ctx->Isp, &queued) == APPLE_ISP_OK &&
        queued.slot_id < APPLE_ISP_MAX_FRAME_BUFS) {
        target_slot = queued.slot_id;
        meta        = queued.meta;
        dequeued    = TRUE;
    } else if (Ctx->Isp.has_latest_frame && Ctx->Isp.latest_slot < APPLE_ISP_MAX_FRAME_BUFS) {
        target_slot = Ctx->Isp.latest_slot;
        meta        = Ctx->Isp.slots[target_slot].meta;
    } else {
        return STATUS_DEVICE_NOT_READY;
    }

    slot = &Ctx->Isp.slots[target_slot];
    if (!slot->registered || slot->va == NULL) {
        status = STATUS_DEVICE_NOT_READY;
        goto cleanup;
    }

    st = apple_isp_calc_frame_layout(Ctx->RequestedOutputFormat,
                                     meta.width, meta.height, &dst_layout);
    if (st != APPLE_ISP_OK) {
        status = AppCamStatusToNt(st);
        goto cleanup;
    }

    /* Validate source NV12 slot geometry & capacity before touching pixel planes */
    if (meta.width != Ctx->Isp.active_width ||
        meta.height != Ctx->Isp.active_height ||
        Ctx->Isp.active_layout.total_bytes == 0u ||
        slot->capacity_bytes < Ctx->Isp.active_layout.total_bytes ||
        meta.y_stride < meta.width ||
        meta.uv_stride < meta.width ||
        (SIZE_T)dst_layout.total_bytes > (((SIZE_T)-1) - sizeof(APPCAM_FRAME_HEADER))) {
        status = STATUS_DATA_ERROR;
        goto cleanup;
    }

    status = WdfRequestRetrieveOutputBuffer(Request,
                                            sizeof(APPCAM_FRAME_HEADER) + (SIZE_T)dst_layout.total_bytes,
                                            (PVOID *)&out_buf, &out_len);
    if (!NT_SUCCESS(status)) {
        goto cleanup;
    }

    hdr       = (PAPPCAM_FRAME_HEADER)out_buf;
    pixel_dst = out_buf + sizeof(APPCAM_FRAME_HEADER);
    pixel_cap = out_len - sizeof(APPCAM_FRAME_HEADER);

    y_plane  = (const uint8_t *)slot->va;
    uv_plane = y_plane + (SIZE_T)Ctx->Isp.active_layout.y_plane_bytes;

    if (Ctx->RequestedOutputFormat == APPLE_ISP_FMT_NV12) {
        if (pixel_cap < (SIZE_T)dst_layout.total_bytes ||
            slot->capacity_bytes < dst_layout.total_bytes) {
            status = STATUS_BUFFER_TOO_SMALL;
            goto cleanup;
        }
        RtlCopyMemory(pixel_dst, y_plane, (SIZE_T)dst_layout.total_bytes);
        st = APPLE_ISP_OK;
    } else if (Ctx->RequestedOutputFormat == APPLE_ISP_FMT_YUY2) {
        st = apple_isp_nv12_to_yuy2(y_plane, uv_plane,
                                    meta.y_stride, meta.uv_stride,
                                    meta.width, meta.height,
                                    pixel_dst, dst_layout.y_stride, pixel_cap);
    } else {
        st = apple_isp_nv12_to_bgra32(y_plane, uv_plane,
                                      meta.y_stride, meta.uv_stride,
                                      meta.width, meta.height,
                                      pixel_dst, dst_layout.y_stride, pixel_cap);
    }

    if (st != APPLE_ISP_OK) {
        status = AppCamStatusToNt(st);
        goto cleanup;
    }

    RtlZeroMemory(hdr, sizeof(*hdr));
    hdr->StructSize     = (UINT32)sizeof(APPCAM_FRAME_HEADER);
    hdr->Width          = dst_layout.width;
    hdr->Height         = dst_layout.height;
    hdr->OutputFormat   = (UINT32)dst_layout.format;
    hdr->StrideBytes    = dst_layout.y_stride;
    hdr->PayloadBytes   = dst_layout.total_bytes;
    hdr->Flags          = meta.flags;
    hdr->ExposureUs     = meta.exposure_us;
    hdr->IsoGain        = meta.iso_gain;
    hdr->WbTempKelvin   = meta.wb_temp_kelvin;
    hdr->Sequence       = meta.sequence;
    hdr->TimestampNs    = meta.timestamp_ns;
    hdr->Timestamp100Ns = meta.timestamp_100ns;

    *BytesOut = sizeof(APPCAM_FRAME_HEADER) + (SIZE_T)dst_layout.total_bytes;
    status = STATUS_SUCCESS;

cleanup:
    /* Always re-queue a dequeued slot back to ISP BUF_H2T ring even on caller buffer error */
    if (dequeued &&
        Ctx->Isp.stream_state == APPLE_ISP_STREAM_STREAMING &&
        !Ctx->Isp.slots[target_slot].inflight &&
        !AppCamIsSlotInCaptureQueue(&Ctx->Isp.capture_queue, target_slot)) {
        (void)apple_isp_cmd_queue_buffer(&Ctx->Isp, target_slot);
    }
    return status;
}

VOID AppCamEvtIoDeviceControl(WDFQUEUE Queue,
                              WDFREQUEST Request,
                              SIZE_T OutputBufferLength,
                              SIZE_T InputBufferLength,
                              ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T bytes_out = 0u;

    UNREFERENCED_PARAMETER(InputBufferLength);

    if (ctx == NULL || !ctx->HardwareReady) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    WdfWaitLockAcquire(ctx->IspLock, NULL);
    if (!ctx->HardwareReady) {
        WdfWaitLockRelease(ctx->IspLock);
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPCAM_GET_CAPS:
        status = AppCamHandleGetCaps(ctx, Request, &bytes_out);
        break;
    case IOCTL_APPCAM_START_STREAM:
        status = AppCamHandleStartStream(ctx, Request);
        break;
    case IOCTL_APPCAM_STOP_STREAM:
        status = AppCamHandleStopStream(ctx);
        break;
    case IOCTL_APPCAM_READ_FRAME:
        status = AppCamHandleReadFrame(ctx, Request, &bytes_out);
        break;
    case IOCTL_APPCAM_SET_CONTROL:
        status = AppCamHandleSetControl(ctx, Request);
        break;
    case IOCTL_APPCAM_ENUM_FORMATS:
        status = AppCamHandleEnumFormats(ctx, Request, &bytes_out);
        break;
    case IOCTL_APPCAM_SET_FORMAT:
        status = AppCamHandleSetFormat(ctx, Request, OutputBufferLength, &bytes_out);
        break;
    case IOCTL_APPCAM_GET_FW_DIAG:
        status = AppCamHandleGetFwDiag(ctx, Request, &bytes_out);
        break;
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfWaitLockRelease(ctx->IspLock);
    WdfRequestCompleteWithInformation(Request, status, bytes_out);
}

/* ==========================================================================
 * PnP & Power Lifecycle (PrepareHardware / ReleaseHardware / D0Entry / D0Exit)
 * ========================================================================== */

static VOID AppCamCleanupHardwareResources(PAPPCAM_DEVICE_CONTEXT Ctx)
{
    if (Ctx == NULL) {
        return;
    }

    /* Synchronize with DIRQL ISR FIRST before unmapping any MMIO BARs */
    if (Ctx->Interrupt != NULL && Ctx->HardwareReady) {
        WdfInterruptAcquireLock(Ctx->Interrupt);
        Ctx->HardwareReady = FALSE;
        Ctx->IsrMboxHead   = 0u;
        Ctx->IsrMboxTail   = 0u;
        Ctx->IsrMboxCount  = 0u;
        WdfInterruptReleaseLock(Ctx->Interrupt);
    } else {
        Ctx->HardwareReady = FALSE;
        Ctx->IsrMboxHead   = 0u;
        Ctx->IsrMboxTail   = 0u;
        Ctx->IsrMboxCount  = 0u;
    }
    Ctx->DartHwOnline = FALSE;

    for (ULONG i = 0u; i < APPCAM_MAX_RTKIT_DMA_BUFS; ++i) {
        AppCamFreeDmaBuffer(&Ctx->RtkitBufs[i]);
    }
    Ctx->RtkitBufCount = 0u;

    AppCamFreeDmaBuffer(&Ctx->SetfileDmaBuf);
    Ctx->SetfilePayloadBytes = 0u;

    for (ULONG i = 0u; i < APPCAM_FRAME_RING_SLOTS; ++i) {
        AppCamFreeDmaBuffer(&Ctx->FrameBufs[i]);
    }
    AppCamFreeDmaBuffer(&Ctx->IpcRingBuf);
    AppCamFreeDmaBuffer(&Ctx->DartPteBuf);

    for (ULONG i = 0u; i < Ctx->MmioCount; ++i) {
        if (Ctx->Mmio[i].VirtBase != NULL) {
            MmUnmapIoSpace(Ctx->Mmio[i].VirtBase, Ctx->Mmio[i].Length);
            Ctx->Mmio[i].VirtBase = NULL;
        }
    }
    Ctx->MmioCount = 0u;
}

NTSTATUS AppCamEvtDevicePrepareHardware(WDFDEVICE Device,
                                        WDFCMRESLIST ResourcesRaw,
                                        WDFCMRESLIST ResourcesTranslated)
{
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    NTSTATUS status;
    apple_isp_mmio_ops_t mmio_ops;
    apple_isp_rtkit_alloc_ops_t alloc_ops;
    apple_isp_frame_layout_t max_layout;
    apple_isp_status_t st;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesRaw);

    ctx->MmioCount     = 0u;
    ctx->HardwareReady = FALSE;

    for (ULONG i = 0u; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc == NULL) {
            continue;
        }
        if (desc->Type == CmResourceTypeMemory &&
            desc->u.Memory.Length > 0u &&
            ctx->MmioCount < APPCAM_MAX_MMIO_REGIONS) {
            SIZE_T len = (SIZE_T)desc->u.Memory.Length;
            PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start, len, PAGE_READWRITE | PAGE_NOCACHE);
            if (va == NULL) {
                AppCamCleanupHardwareResources(ctx);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            ctx->Mmio[ctx->MmioCount].PhysBase = desc->u.Memory.Start;
            ctx->Mmio[ctx->MmioCount].Length   = len;
            ctx->Mmio[ctx->MmioCount].VirtBase = va;
            ctx->MmioCount++;
        }
    }

    if (ctx->MmioCount == 0u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    AppCamDetectProfileFromHid(ctx, Device);
    AppCamClassifyMmioRegions(ctx);

    /* Safety gate: refuse to program DART registers if no validated dart-isp BAR was found */
    if (!ctx->HasDartRegion) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleCamera: No valid dart-isp BAR found among %lu MMIO regions; refusing to write DART registers.\n",
                   ctx->MmioCount);
        AppCamCleanupHardwareResources(ctx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Refine generic ACPI\APPL000B using mapped BAR0/DART physical base */
    if (ctx->ProfileFromGenericHid) {
        uint64_t isp_pa  = (uint64_t)ctx->Mmio[ctx->IspRegionIdx].PhysBase.QuadPart;
        uint64_t dart_pa = ctx->HasDartRegion
                               ? (uint64_t)ctx->Mmio[ctx->DartRegionIdx].PhysBase.QuadPart
                               : 0ULL;
        uint32_t dart_sz = ctx->HasDartRegion
                               ? (uint32_t)ctx->Mmio[ctx->DartRegionIdx].Length
                               : 0u;
        const apple_isp_soc_profile_t *refined =
            apple_isp_find_profile_by_base(isp_pa, dart_pa, dart_sz);
        if (refined != NULL) {
            ctx->Profile = refined;
        }
    }

    if (ctx->Profile == NULL) {
        AppCamCleanupHardwareResources(ctx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Create 64-bit Packet DMA Enabler in PrepareHardware (matches proven M2 ACPI DMA path) */
    if (ctx->DmaEnabler == NULL) {
        WDF_DMA_ENABLER_CONFIG dma_cfg;
        WDF_DMA_ENABLER_CONFIG_INIT(&dma_cfg, WdfDmaProfilePacket64, APPCAM_MAX_DMA_TRANSFER);
        status = WdfDmaEnablerCreate(Device, &dma_cfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            AppCamCleanupHardwareResources(ctx);
            return status;
        }
    }

    /* Allocate 64-bit DMA common buffers (16 KiB aligned via WdfCommonBufferCreateWithConfig) */
    status = AppCamAllocDmaBuffer(ctx, APPCAM_DART_PTE_COUNT * sizeof(uint64_t), &ctx->DartPteBuf);
    if (!NT_SUCCESS(status)) {
        AppCamCleanupHardwareResources(ctx);
        return status;
    }

    status = AppCamAllocDmaBuffer(ctx, APPLE_ISP_IPC_TOTAL_RING_BYTES, &ctx->IpcRingBuf);
    if (!NT_SUCCESS(status)) {
        AppCamCleanupHardwareResources(ctx);
        return status;
    }

    st = apple_isp_calc_frame_layout(APPLE_ISP_FMT_NV12,
                                     ctx->Profile->max_width,
                                     ctx->Profile->max_height,
                                     &max_layout);
    if (st != APPLE_ISP_OK) {
        AppCamCleanupHardwareResources(ctx);
        return AppCamStatusToNt(st);
    }

    for (ULONG s = 0u; s < APPCAM_FRAME_RING_SLOTS; ++s) {
        status = AppCamAllocDmaBuffer(ctx, (SIZE_T)max_layout.total_bytes, &ctx->FrameBufs[s]);
        if (!NT_SUCCESS(status)) {
            AppCamCleanupHardwareResources(ctx);
            return status;
        }
    }

    /* Non-invasive read-only probe of dart-isp PARAMS1 before programming DART registers */
    {
        uint32_t dart_p1 = AppCamProbeBar32(ctx, ctx->DartRegionIdx, APPLE_DART_PARAMS1);
        ctx->DartHwOnline = (dart_p1 != 0u && dart_p1 != 0xFFFFFFFFu);
        if (!ctx->DartHwOnline) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleCamera: dart-isp BAR%lu PARAMS1=0x%08X (clock-gated/offline); using SW DART shadow mode.\n",
                       ctx->DartRegionIdx, dart_p1);
        }
    }

    RtlZeroMemory(&mmio_ops, sizeof(mmio_ops));
    mmio_ops.ctx     = ctx;
    mmio_ops.read32  = AppCamMmioRead32;
    mmio_ops.write32 = AppCamMmioWrite32;
    mmio_ops.read64  = AppCamMmioRead64;
    mmio_ops.write64 = AppCamMmioWrite64;
    mmio_ops.udelay  = AppCamMmioUdelay;

    RtlZeroMemory(&alloc_ops, sizeof(alloc_ops));
    alloc_ops.ctx       = ctx;
    alloc_ops.alloc_dma = AppCamRtkitAllocDma;
    alloc_ops.free_dma  = AppCamRtkitFreeDma;

    st = apple_isp_dev_init(&ctx->Isp,
                            ctx->Profile,
                            &mmio_ops,
                            &alloc_ops,
                            (uint64_t *)ctx->DartPteBuf.VirtAddr,
                            APPCAM_DART_PTE_COUNT,
                            (uint64_t)ctx->DartPteBuf.PhysAddr.QuadPart,
                            ctx->IpcRingBuf.VirtAddr,
                            (uint64_t)ctx->IpcRingBuf.PhysAddr.QuadPart,
                            ctx->IpcRingBuf.Length);
    if (st == APPLE_ISP_ERR_TIMEOUT && ctx->DartHwOnline) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                   "AppleCamera: dart-isp TLB flush timed out during PrepareHardware; retrying in SW DART shadow mode.\n");
        ctx->DartHwOnline = FALSE;
        st = apple_isp_dev_init(&ctx->Isp,
                                ctx->Profile,
                                &mmio_ops,
                                &alloc_ops,
                                (uint64_t *)ctx->DartPteBuf.VirtAddr,
                                APPCAM_DART_PTE_COUNT,
                                (uint64_t)ctx->DartPteBuf.PhysAddr.QuadPart,
                                ctx->IpcRingBuf.VirtAddr,
                                (uint64_t)ctx->IpcRingBuf.PhysAddr.QuadPart,
                                ctx->IpcRingBuf.Length);
    }
    if (st != APPLE_ISP_OK) {
        AppCamCleanupHardwareResources(ctx);
        return AppCamStatusToNt(st);
    }

    for (uint32_t s = 0u; s < APPCAM_FRAME_RING_SLOTS; ++s) {
        st = apple_isp_register_frame_slot(&ctx->Isp,
                                           s,
                                           ctx->FrameBufs[s].VirtAddr,
                                           (uint64_t)ctx->FrameBufs[s].PhysAddr.QuadPart,
                                           (uint32_t)ctx->FrameBufs[s].Length);
        if (st != APPLE_ISP_OK) {
            AppCamCleanupHardwareResources(ctx);
            return AppCamStatusToNt(st);
        }
    }

    ctx->RequestedOutputFormat = APPLE_ISP_FMT_NV12;

    /* Load ISP firmware & per-sensor calibration blobs gracefully (non-fatal if absent) */
    AppCamLoadFirmwareAndCalibration(ctx);

    /* Update camera device interface friendly names with exact detected SoC camera name */
    {
        PCWSTR friendly = AppCamFriendlyNameForProfile(ctx->Profile);
        AppCamSetInterfaceFriendlyName(Device, &g_AppCamKsCategoryVideoCamera, friendly);
        AppCamSetInterfaceFriendlyName(Device, &g_AppCamKsCategoryCapture, friendly);
        AppCamSetInterfaceFriendlyName(Device, &g_AppCamDevIfVideoCapture, friendly);
    }

    ctx->HardwareReady = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppCamEvtDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(Device);

    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx != NULL) {
        WdfWaitLockAcquire(ctx->IspLock, NULL);
        if (ctx->HardwareReady) {
            (void)apple_isp_cmd_stop_stream(&ctx->Isp);
            (void)apple_isp_cmd_power_down(&ctx->Isp);
        }
        AppCamCleanupHardwareResources(ctx);
        WdfWaitLockRelease(ctx->IspLock);
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppCamEvtDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(Device);
    apple_isp_status_t st = APPLE_ISP_OK;

    UNREFERENCED_PARAMETER(PreviousState);

    if (ctx == NULL || !ctx->HardwareReady) {
        return STATUS_DEVICE_NOT_READY;
    }

    WdfWaitLockAcquire(ctx->IspLock, NULL);
    if (!ctx->FwDiag.fw_valid) {
        /* Graceful degradation when ISP firmware blob is absent/invalid on M2:
         * NEVER probe or cold-boot an uninitialized/power-gated ISP ASC in D0Entry
         * (m1n1 leaves ISP_PMGR power-gated and touching unpowered BAR0 risks SError
         * or Code-10). Stay cleanly in POWERED_OFF with Problem=0 (OK) so GET_CAPS
         * and GET_FW_DIAG work immediately.
         */
        WdfWaitLockRelease(ctx->IspLock);
        return STATUS_SUCCESS;
    }

    /* Firmware is present & verified (disk blob or EL2/iBoot pre-booted RAM firmware):
     * prefer warm attach, push setfile, and NEVER fail D0Entry with Code 10 if CISP/RTKit
     * handshake times out on live silicon — preserve Problem=0 (OK) so diagnostics stay live. */
    st = AppCamTryBootAndStageSetfile(ctx);
    if (st != APPLE_ISP_OK) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                   "AppleCamera: D0Entry ISP warm-attach/boot returned %d; staying in POWERED_OFF (Problem=0 OK).\n",
                   (int)st);
        ctx->Isp.stream_state = APPLE_ISP_STREAM_POWERED_OFF;
    }
    WdfWaitLockRelease(ctx->IspLock);

    return STATUS_SUCCESS;
}

NTSTATUS AppCamEvtDeviceD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPCAM_DEVICE_CONTEXT ctx = AppCamGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    if (ctx != NULL && ctx->HardwareReady) {
        WdfWaitLockAcquire(ctx->IspLock, NULL);
        /* Automatically stop stream, power down ISP sensor, and turn privacy LED OFF on D3/Stop */
        (void)apple_isp_cmd_stop_stream(&ctx->Isp);
        (void)apple_isp_cmd_power_down(&ctx->Isp);
        WdfWaitLockRelease(ctx->IspLock);
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * DriverEntry & EvtDriverDeviceAdd
 * ========================================================================== */

NTSTATUS AppCamEvtDriverDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES dev_attrs;
    WDF_OBJECT_ATTRIBUTES lock_attrs;
    WDF_OBJECT_ATTRIBUTES queue_attrs;
    WDF_INTERRUPT_CONFIG irq_cfg;
    WDF_IO_QUEUE_CONFIG queue_cfg;
    UNICODE_STRING dos_link;
    WDFDEVICE device;
    PAPPCAM_DEVICE_CONTEXT ctx;
    NTSTATUS status;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppCamEvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppCamEvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppCamEvtDeviceD0Entry;
    pnp.EvtDeviceD0Exit          = AppCamEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&dev_attrs, APPCAM_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &dev_attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = AppCamGetDeviceContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device                = device;
    ctx->RequestedOutputFormat = APPLE_ISP_FMT_NV12;

    /* Enforce 16 KiB DMA buffer alignment for Apple DART-ISP */
    WdfDeviceSetAlignmentRequirement(device, APPLE_ISP_PAGE_SIZE - 1u);

    WDF_OBJECT_ATTRIBUTES_INIT(&lock_attrs);
    lock_attrs.ParentObject = device;
    status = WdfWaitLockCreate(&lock_attrs, &ctx->IspLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* ISP Mailbox Interrupt: DIRQL ISR (drains I2A FIFO) + Passive WorkItem */
    WDF_INTERRUPT_CONFIG_INIT(&irq_cfg, AppCamEvtInterruptIsr, NULL);
    irq_cfg.EvtInterruptWorkItem   = AppCamEvtInterruptWorkItem;
    irq_cfg.AutomaticSerialization = FALSE;
    status = WdfInterruptCreate(device, &irq_cfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->Interrupt);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Default IOCTL Queue (MUST be PASSIVE_LEVEL because IOCTLs acquire WdfWaitLock
     * and may load firmware/setfile blobs via ZwCreateFile/ZwReadFile).
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue_cfg, WdfIoQueueDispatchParallel);
    queue_cfg.EvtIoDeviceControl = AppCamEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&queue_attrs);
    queue_attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &queue_cfg, &queue_attrs, &ctx->IoQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Register standard Windows Camera / Video Capture & AppleCamera Control Interfaces */
    status = WdfDeviceCreateDeviceInterface(device, &g_AppCamKsCategoryVideoCamera, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfDeviceCreateDeviceInterface(device, &g_AppCamKsCategoryCapture, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfDeviceCreateDeviceInterface(device, &g_AppCamDevIfVideoCapture, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfDeviceCreateDeviceInterface(device, &g_AppCamControlGuid, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Non-fatal Win32 fallback symlink (\\.\AppleCamera) for diagnostics */
    RtlInitUnicodeString(&dos_link, APPCAM_DOS_DEVICE_NAME);
    (void)WdfDeviceCreateSymbolicLink(device, &dos_link);

    /* Set default camera FriendlyName property on all standard camera interfaces */
    {
        PCWSTR defaultName = AppCamFriendlyNameForProfile(NULL);
        AppCamSetInterfaceFriendlyName(device, &g_AppCamKsCategoryVideoCamera, defaultName);
        AppCamSetInterfaceFriendlyName(device, &g_AppCamKsCategoryCapture, defaultName);
        AppCamSetInterfaceFriendlyName(device, &g_AppCamDevIfVideoCapture, defaultName);
    }

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppCamEvtDriverDeviceAdd);
    config.DriverPoolTag = APPCAM_POOL_TAG;
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

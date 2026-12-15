/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Windows 11 ARM64 ACX Audio Driver Shell
 *
 * Bridges Windows Audio Class Extension (ACX 1.1) Render & Capture circuits
 * to the freestanding Apple Silicon audio core:
 *   - Mandatory real-time Q31 Speaker Protection DSP (apple_speaker_dsp)
 *   - Apple ADMAC 16 KiB-aligned cyclic DMA rings:
 *       * admac-sio       (BAR0 @ 0x238200000, IRQ 760): speakers TX, HP TX, TRRS mic RX
 *       * admac-aop-audio (BAR4 @ 0x24A980000, IRQ 359): built-in 3-mic FLOAT_LE array RX ch 1
 *   - Apple MCA 6-ch (Mac16,5 T6041) / 4-ch (J413 T8112) TDM & I2S (apple_mca)
 *       * Dedicated MCA switch/DMA BAR5 (0x238300000) or bounds-safe fallback
 *   - 6x/4x TI SN012776 smart speaker amps + 16-bit BE Cirrus Logic CS42L84 jack/headset codec
 *   - EL2 AOP audio power control page (0xF4008000 + 0x30, validated via magic 0x424C0000)
 */

#include "apple_audio_acx.h"

/* Unique circuit component GUIDs for Apple Silicon Render & Capture */
/* {4E9F6041-A0D1-4B88-9C11-513800000001} */
static const GUID APPLE_RENDER_CIRCUIT_GUID = {
    0x4e9f6041, 0xa0d1, 0x4b88, { 0x9c, 0x11, 0x51, 0x38, 0x00, 0x00, 0x00, 0x01 }
};

/* {4E9F6041-A0D1-4B88-9C11-513800000002} */
static const GUID APPLE_CAPTURE_CIRCUIT_GUID = {
    0x4e9f6041, 0xa0d1, 0x4b88, { 0x9c, 0x11, 0x51, 0x38, 0x00, 0x00, 0x00, 0x02 }
};

/* {4E9F6041-A0D1-4B88-9C11-513800000003} */
static const GUID APPLE_HEADPHONE_CIRCUIT_GUID = {
    0x4e9f6041, 0xa0d1, 0x4b88, { 0x9c, 0x11, 0x51, 0x38, 0x00, 0x00, 0x00, 0x03 }
};

/* {4E9F6041-A0D1-4B88-9C11-513800000004} */
static const GUID APPLE_HDMI_CIRCUIT_GUID = {
    0x4e9f6041, 0xa0d1, 0x4b88, { 0x9c, 0x11, 0x51, 0x38, 0x00, 0x00, 0x00, 0x04 }
};

DECLARE_CONST_UNICODE_STRING(g_RenderCircuitName,    L"AppleSpeakerRender0");
DECLARE_CONST_UNICODE_STRING(g_HeadphoneCircuitName, L"AppleHeadphoneRender0");
DECLARE_CONST_UNICODE_STRING(g_CaptureCircuitName,   L"AppleMicCapture0");
DECLARE_CONST_UNICODE_STRING(g_HdmiCircuitName,      L"AppleHdmiAudioRender0");

/* ==========================================================================
 * Global WDF Control Device State for WinPE / Console Diagnostics
 *   Device : \Device\AppleAudioDiag
 *   Symlink: \DosDevices\AppleAudioDiag (user-mode: \\.\AppleAudioDiag)
 *
 * Protected by g_DiagLock + EX_RUNDOWN_REF so diagnostic IOCTLs never race
 * with FDO removal or driver unload and never interfere with ACX dispatch.
 * ========================================================================== */
static KSPIN_LOCK                  g_DiagLock;
static PAPPLE_AUDIO_DEVICE_CONTEXT g_DiagDevCtx = NULL;
static WDFDEVICE                   g_DiagControlDevice = NULL;
static EX_RUNDOWN_REF              g_DiagRundown;
static BOOLEAN                     g_DiagRundownActive = FALSE;

/* ==========================================================================
 * Device Parameters Registry Telemetry (PASSIVE_LEVEL, non-fatal)
 *   HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\<HID>\<Inst>\Device Parameters
 *   DWORDs: AudioInitStage, AudioFailStage, AudioFailStatus, AudioLastVolDb,
 *           AudioLastMute, AudioStreamCount, AudioRtPkts, AudioRenderPkts,
 *           AudioAmpOk, AudioHwReady
 * ========================================================================== */

static VOID AppleAudio_WriteDiagRegUlong(_In_opt_ WDFDEVICE Device,
                                         _In_opt_ PCWSTR ValueName,
                                         _In_ ULONG Value) {
    if (Device == NULL || ValueName == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    WDFKEY hKey = NULL;
    NTSTATUS regSt = WdfDeviceOpenRegistryKey(
        Device,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE,
        WDF_NO_OBJECT_ATTRIBUTES,
        &hKey);
    if (!NT_SUCCESS(regSt) || hKey == NULL) {
        return;
    }
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, ValueName);
    (void)WdfRegistryAssignULong(hKey, &uName, Value);
    WdfRegistryClose(hKey);
}

static VOID AppleAudio_RecordStage(_In_opt_ WDFDEVICE Device, _In_ ULONG Stage) {
    AppleAudio_WriteDiagRegUlong(Device, L"AudioInitStage", Stage);
}

static VOID AppleAudio_RecordFailure(_In_opt_ WDFDEVICE Device,
                                     _In_ ULONG Stage,
                                     _In_ NTSTATUS Status) {
    AppleAudio_WriteDiagRegUlong(Device, L"AudioFailStage", Stage);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioFailStatus", (ULONG)Status);
}

static VOID AppleAudio_AssignRegUlong(_In_ WDFKEY Key,
                                      _In_ PCWSTR ValueName,
                                      _In_ ULONG Value) {
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, ValueName);
    (void)WdfRegistryAssignULong(Key, &uName, Value);
}

/* Publish rich live telemetry snapshot into Device Parameters in a single passive-level
 * registry open/close. NEVER invoked from SetRenderPacket, ISR, or DPC! */
static VOID AppleAudio_PublishDiagTelemetry(_In_opt_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    if (DevCtx == NULL || DevCtx->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFKEY hKey = NULL;
    NTSTATUS regSt = WdfDeviceOpenRegistryKey(
        DevCtx->Device,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE,
        WDF_NO_OBJECT_ATTRIBUTES,
        &hKey);
    if (!NT_SUCCESS(regSt) || hKey == NULL) {
        return;
    }

    ULONG irqCount = (ULONG)InterlockedCompareExchange(&DevCtx->TotalAdmacTx0Irqs, 0, 0);
    ULONG dpcPkts = (ULONG)InterlockedCompareExchange(&DevCtx->TotalDpcPacketsNotified, 0, 0);
    ULONG renderPkts = (ULONG)InterlockedCompareExchange(&DevCtx->TotalRenderPacketsSubmitted, 0, 0);
    ULONG aopIrqCount = (ULONG)InterlockedCompareExchange(&DevCtx->TotalAopRxIrqs, 0, 0);
    ULONG capDpcPkts = (ULONG)InterlockedCompareExchange(&DevCtx->TotalCaptureDpcNotified, 0, 0);
    ULONG capReadPkts = (ULONG)InterlockedCompareExchange(&DevCtx->TotalCapturePacketsRead, 0, 0);
    ULONG capMatPkts = (ULONG)InterlockedCompareExchange(&DevCtx->TotalCapturePacketsMaterialized, 0, 0);
    ULONG capLastPeak = (ULONG)InterlockedCompareExchange(&DevCtx->LastCapturePeakPcm16, 0, 0);
    ULONG csTipCtl = DevCtx->HeadphoneCodecReady
                         ? (((ULONG)DevCtx->HeadphoneCodec.tip_ctl2_raw << 8) |
                            (ULONG)DevCtx->HeadphoneCodec.tip_ctl_raw)
                         : 0U;
    ULONG xrunCount = DevCtx->Admac.tx[APPLE_T8112_ADMAC_SPK_TX_CH].xrun_count;
    ULONG csPlugStatus = DevCtx->HeadphoneCodecReady
                             ? (ULONG)DevCtx->HeadphoneCodec.last_plug_status_raw
                             : 0U;
    ULONG csJackState = DevCtx->HeadphoneCodecReady
                            ? (ULONG)DevCtx->HeadphoneCodec.jack_state
                            : 0U;
    ULONG csPllLocked = (DevCtx->HeadphoneCodecReady && DevCtx->HeadphoneCodec.pll_locked)
                            ? 1U
                            : 0U;
    ULONG csVolCode = DevCtx->HeadphoneCodecReady
                          ? (ULONG)DevCtx->HeadphoneCodec.last_vol_code
                          : (ULONG)CS42L84_HP_VOL_MUTE;
    ULONG csVolErr  = DevCtx->HeadphoneCodecReady
                          ? (ULONG)(int32_t)DevCtx->HeadphoneCodec.last_vol_err
                          : (ULONG)(int32_t)APPLE_AUD_ERR_NOT_READY;
    ULONG csImpOhms = DevCtx->HeadphoneCodecReady
                          ? (ULONG)DevCtx->HeadphoneCodec.measured_ohms
                          : 0U;
    ULONG csImpCls  = DevCtx->HeadphoneCodecReady
                          ? (ULONG)DevCtx->HeadphoneCodec.imp_class
                          : 0U;
    ULONG csOmtp    = (DevCtx->HeadphoneCodecReady && DevCtx->HeadphoneCodec.omtp_pinout)
                          ? 1U
                          : 0U;

    AppleAudio_AssignRegUlong(hKey, L"AudioIrqCount",       irqCount);
    AppleAudio_AssignRegUlong(hKey, L"AudioDpcPkts",        dpcPkts);
    AppleAudio_AssignRegUlong(hKey, L"AudioRenderPkts",     renderPkts);
    AppleAudio_AssignRegUlong(hKey, L"AudioAopIrqCount",    aopIrqCount);
    AppleAudio_AssignRegUlong(hKey, L"AudioCapDpcPkts",     capDpcPkts);
    AppleAudio_AssignRegUlong(hKey, L"AudioCapReadPkts",    capReadPkts);
    AppleAudio_AssignRegUlong(hKey, L"AudioCapMatPkts",     capMatPkts);
    AppleAudio_AssignRegUlong(hKey, L"AudioCapLastPeak",    capLastPeak);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42TipCtl",     csTipCtl);
    AppleAudio_AssignRegUlong(hKey, L"AudioActiveCapRoute", (ULONG)DevCtx->ActiveCaptureRoute);
    AppleAudio_AssignRegUlong(hKey, L"AudioAopReady",       DevCtx->AopAdmacReady ? 1U : 0U);
    AppleAudio_AssignRegUlong(hKey, L"AudioPacketSize",     DevCtx->LastPacketSize);
    AppleAudio_AssignRegUlong(hKey, L"AudioPacketCount",    DevCtx->LastPacketCount);
    AppleAudio_AssignRegUlong(hKey, L"AudioPeriodBytes",    DevCtx->LastPeriodBytes);
    AppleAudio_AssignRegUlong(hKey, L"AudioDmaBufBytes",    DevCtx->LastDmaBufBytes);
    AppleAudio_AssignRegUlong(hKey, L"AudioExactMatch",     DevCtx->LastExactMatch);
    AppleAudio_AssignRegUlong(hKey, L"AudioXrunCount",      xrunCount);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42PlugStatus", csPlugStatus);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42JackState",  csJackState);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42PllLocked",  csPllLocked);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42VolCode",    csVolCode);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42VolErr",     csVolErr);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42ImpOhms",    csImpOhms);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42ImpClass",   csImpCls);
    AppleAudio_AssignRegUlong(hKey, L"AudioCs42Omtp",       csOmtp);
    AppleAudio_AssignRegUlong(hKey, L"AudioIopReady",       DevCtx->IopAudioReady ? 1U : 0U);
    AppleAudio_AssignRegUlong(hKey, L"AudioEl2AopMode",     DevCtx->El2AopAudioMode ? 1U : 0U);
    {
        ULONG el2AudStat = 0U;
        if (DevCtx->El2CtrlValid && DevCtx->El2CtrlVa != NULL) {
            el2AudStat = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_AUDIO_STATUS_OFF));
        }
        AppleAudio_AssignRegUlong(hKey, L"AudioEl2AopStat", el2AudStat);
    }
    AppleAudio_AssignRegUlong(hKey, L"AudioHdmiConn",       DevCtx->HdmiAudio.connected ? 1U : 0U);
    AppleAudio_AssignRegUlong(hKey, L"AudioHdmiJackChg",    DevCtx->HdmiAudio.jack_change_count);
    AppleAudio_AssignRegUlong(hKey, L"AudioMcaSwLen",       DevCtx->McaSwitchBar.Length);

    WdfRegistryClose(hKey);
}

/* ==========================================================================
 * Freestanding Core <-> Windows Kernel MMIO / I2C / EL2 / Safety Adapters
 * ========================================================================== */

static uint32_t AppleAudio_MmioRead32(void *ctx, uint32_t offset) {
    PAPPLE_MMIO_BAR bar = (PAPPLE_MMIO_BAR)ctx;
    if (!bar || !bar->Va || offset > bar->Length || (bar->Length - offset) < sizeof(ULONG)) {
        return 0U;
    }
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)bar->Va + offset));
}

static void AppleAudio_MmioWrite32(void *ctx, uint32_t offset, uint32_t value) {
    PAPPLE_MMIO_BAR bar = (PAPPLE_MMIO_BAR)ctx;
    if (!bar || !bar->Va || offset > bar->Length || (bar->Length - offset) < sizeof(ULONG)) {
        return;
    }
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)bar->Va + offset), value);
}

/* ==========================================================================
 * ARM64 Non-Coherent DMA Buffer Helpers (MmWriteCombined -> MmNonCached + 16 KiB PA)
 *
 * AUD0 has _CCA = 1 in ACPI while admac-base-ns / admac-aop-audio (and bypassed
 * DART rings) are non-coherent DMA masters outside the CPU Inner-Shareable domain.
 * Using MmWriteCombined (Normal Non-Cacheable on ARM64: burst write-combining
 * stores) MUST be paired with a full System DSB (`dsb sy`) — NOT merely
 * KeMemoryBarrier() (`dmb ish`, Inner-Shareable only!) — so write-combining
 * buffers drain completely to Outer-Shareable/System DRAM before ADMAC reads.
 * ========================================================================== */

static __forceinline VOID AppleAudio_DmaFullBarrier(VOID) {
#if defined(_M_ARM64) && defined(_ARM64_BARRIER_SY)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeFlushWriteBuffer();
    KeMemoryBarrier();
#endif
}

static VOID AppleAudio_ZeroUncachedDmaNoFence(_Out_writes_bytes_(Bytes) PVOID Dst,
                                              _In_ ULONG Bytes) {
    if (Dst == NULL || Bytes == 0U) {
        return;
    }
    PUCHAR ptr = (PUCHAR)Dst;
    ULONG rem = Bytes;
    if (rem >= 4U && (((ULONG_PTR)ptr & 7U) != 0U)) {
        *(volatile uint32_t *)(volatile void *)ptr = 0U;
        ptr += 4U;
        rem -= 4U;
    }
    volatile uint64_t *p64 = (volatile uint64_t *)(volatile void *)ptr;
    while (rem >= 8U) {
        *p64++ = 0ULL;
        rem -= 8U;
    }
    volatile uint32_t *p32 = (volatile uint32_t *)(volatile void *)p64;
    while (rem >= 4U) {
        *p32++ = 0U;
        rem -= 4U;
    }
}

static VOID AppleAudio_ZeroUncachedDma(_Out_writes_bytes_(Bytes) PVOID Dst,
                                       _In_ ULONG Bytes) {
    if (Dst == NULL || Bytes == 0U) {
        return;
    }
    AppleAudio_ZeroUncachedDmaNoFence(Dst, Bytes);
    AppleAudio_DmaFullBarrier();
}

static VOID AppleAudio_WriteUncachedDmaNoFence(_Out_writes_bytes_(Bytes) PVOID Dst,
                                               _In_reads_bytes_(Bytes) const VOID *Src,
                                               _In_ ULONG Bytes) {
    if (Dst == NULL || Src == NULL || Bytes == 0U) {
        return;
    }
    volatile uint32_t *d = (volatile uint32_t *)Dst;
    const uint32_t *s = (const uint32_t *)Src;
    ULONG words = Bytes / (ULONG)sizeof(uint32_t);
    for (ULONG i = 0U; i < words; ++i) {
        d[i] = s[i];
    }
}

static VOID AppleAudio_WriteUncachedDma(_Out_writes_bytes_(Bytes) PVOID Dst,
                                        _In_reads_bytes_(Bytes) const VOID *Src,
                                        _In_ ULONG Bytes) {
    if (Dst == NULL || Src == NULL || Bytes == 0U) {
        return;
    }
    AppleAudio_WriteUncachedDmaNoFence(Dst, Src, Bytes);
    AppleAudio_DmaFullBarrier();
}

static VOID AppleAudio_ReadUncachedDma(_Out_writes_bytes_(Bytes) VOID *Dst,
                                       _In_reads_bytes_(Bytes) const VOID *Src,
                                       _In_ ULONG Bytes) {
    if (Dst == NULL || Src == NULL || Bytes == 0U) {
        return;
    }
    AppleAudio_DmaFullBarrier();
    uint32_t *d = (uint32_t *)Dst;
    const volatile uint32_t *s = (const volatile uint32_t *)Src;
    ULONG words = Bytes / (ULONG)sizeof(uint32_t);
    if (words > 0U && (((ULONG_PTR)s & 7U) != 0U)) {
        *d++ = *s++;
        words--;
    }
    const volatile uint64_t *s64 = (const volatile uint64_t *)(const volatile void *)s;
    while (words >= 2U) {
        uint64_t q = *s64++;
        d[0] = (uint32_t)(q & 0xFFFFFFFFULL);
        d[1] = (uint32_t)(q >> 32);
        d += 2;
        words -= 2U;
    }
    if (words > 0U) {
        const volatile uint32_t *tail = (const volatile uint32_t *)(const volatile void *)s64;
        *d = *tail;
    }
}

static VOID AppleAudio_WriteUncachedDmaRingNoFence(_Out_writes_bytes_(RingBytes) PVOID RingVa,
                                                   _In_ ULONG RingBytes,
                                                   _In_ ULONG OffsetBytes,
                                                   _In_reads_bytes_(Bytes) const VOID *Src,
                                                   _In_ ULONG Bytes) {
    if (RingVa == NULL || Src == NULL || RingBytes == 0U || Bytes == 0U || Bytes > RingBytes) {
        return;
    }
    ULONG off = OffsetBytes % RingBytes;
    ULONG first = RingBytes - off;
    if (first >= Bytes) {
        AppleAudio_WriteUncachedDmaNoFence((PUCHAR)RingVa + off, Src, Bytes);
    } else {
        AppleAudio_WriteUncachedDmaNoFence((PUCHAR)RingVa + off, Src, first);
        AppleAudio_WriteUncachedDmaNoFence(RingVa, (const UCHAR *)Src + first, Bytes - first);
    }
}

static VOID AppleAudio_ZeroUncachedDmaRingNoFence(_Out_writes_bytes_(RingBytes) PVOID RingVa,
                                                  _In_ ULONG RingBytes,
                                                  _In_ ULONG OffsetBytes,
                                                  _In_ ULONG Bytes) {
    if (RingVa == NULL || RingBytes == 0U || Bytes == 0U || Bytes > RingBytes) {
        return;
    }
    ULONG off = OffsetBytes % RingBytes;
    ULONG first = RingBytes - off;
    if (first >= Bytes) {
        AppleAudio_ZeroUncachedDmaNoFence((PUCHAR)RingVa + off, Bytes);
    } else {
        AppleAudio_ZeroUncachedDmaNoFence((PUCHAR)RingVa + off, first);
        AppleAudio_ZeroUncachedDmaNoFence(RingVa, Bytes - first);
    }
}

static VOID AppleAudio_ZeroUncachedDmaRing(_Out_writes_bytes_(RingBytes) PVOID RingVa,
                                           _In_ ULONG RingBytes,
                                           _In_ ULONG OffsetBytes,
                                           _In_ ULONG Bytes) {
    if (RingVa == NULL || RingBytes == 0U || Bytes == 0U || Bytes > RingBytes) {
        return;
    }
    AppleAudio_ZeroUncachedDmaRingNoFence(RingVa, RingBytes, OffsetBytes, Bytes);
    AppleAudio_DmaFullBarrier();
}

static NTSTATUS AppleAudio_AllocUncachedDmaBuffer(_In_ ULONG SizeBytes,
                                                  _Out_ PVOID *OutVa,
                                                  _Out_ PHYSICAL_ADDRESS *OutPa,
                                                  _Out_ PVOID *OutRawAlloc,
                                                  _Out_ PSIZE_T OutRawSize,
                                                  _Out_ MEMORY_CACHING_TYPE *OutCacheType) {
    if (!OutVa || !OutPa || !OutRawAlloc || !OutRawSize || !OutCacheType) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutVa          = NULL;
    OutPa->QuadPart = 0;
    *OutRawAlloc    = NULL;
    *OutRawSize     = 0;
    *OutCacheType   = MmNonCached;

    if (SizeBytes == 0U || SizeBytes > (16U * 1024U * 1024U)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Pad backing allocation to a 16 KiB multiple plus 16 KiB alignment slack so
     * Apple Silicon ADMAC / DART always receives a 16 KiB-aligned, 16 KiB-page-backed
     * contiguous physical buffer even when logical ring size is compact (e.g. 46080 B).
     */
    SIZE_T pageRoundedBytes = ((SIZE_T)SizeBytes + (SIZE_T)(APPLE_AUDIO_PAGE_SIZE - 1U)) &
                              ~((SIZE_T)(APPLE_AUDIO_PAGE_SIZE - 1U));
    SIZE_T allocBytes = pageRoundedBytes + (SIZE_T)APPLE_AUDIO_PAGE_SIZE;
    PHYSICAL_ADDRESS lowest, highest, boundary;
    lowest.QuadPart   = 0;
    highest.QuadPart  = 0x7FFFFFFFFFFFFFFFLL;
    boundary.QuadPart = 0;

    /* Prefer MmWriteCombined (Normal Non-Cacheable on ARM64: burst write-combining,
     * still 100% cache-coherent with non-coherent ADMAC); fall back to MmNonCached. */
    MEMORY_CACHING_TYPE cacheType = MmWriteCombined;
    PVOID raw = MmAllocateContiguousMemorySpecifyCache(
        allocBytes, lowest, highest, boundary, cacheType);
    if (raw == NULL) {
        cacheType = MmNonCached;
        raw = MmAllocateContiguousMemorySpecifyCache(
            allocBytes, lowest, highest, boundary, cacheType);
    }
    if (raw == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
    ULONGLONG mask = (ULONGLONG)(APPLE_AUDIO_PAGE_SIZE - 1U);
    ULONGLONG rawPaVal = (ULONGLONG)rawPa.QuadPart;
    ULONGLONG alignedPaVal = (rawPaVal + mask) & ~mask;
    SIZE_T pad = (SIZE_T)(alignedPaVal - rawPaVal);

    PVOID alignedVa = (PVOID)((PUCHAR)raw + pad);
    PHYSICAL_ADDRESS alignedPa;
    alignedPa.QuadPart = (LONGLONG)alignedPaVal;

    AppleAudio_ZeroUncachedDma(alignedVa, SizeBytes);

    *OutVa        = alignedVa;
    *OutPa        = alignedPa;
    *OutRawAlloc  = raw;
    *OutRawSize   = allocBytes;
    *OutCacheType = cacheType;
    return STATUS_SUCCESS;
}

static VOID AppleAudio_FreeUncachedDmaBuffer(_In_opt_ PVOID RawAlloc,
                                             _In_ SIZE_T RawSize,
                                             _In_ MEMORY_CACHING_TYPE CacheType) {
    if (RawAlloc != NULL && RawSize > 0U) {
        MmFreeContiguousMemorySpecifyCache(RawAlloc, RawSize, CacheType);
    }
}

static BOOLEAN AppleAudio_SetEl2AopAudioStream(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                               _In_ ULONG BitMask,
                                               _In_ BOOLEAN Enable) {
    if (!DevCtx) {
        return FALSE;
    }

    ExAcquireFastMutex(&DevCtx->El2AopPowerLock);

    if (!DevCtx->El2CtrlValid || DevCtx->El2CtrlVa == NULL) {
        if ((BitMask & APPLE_EL2_AOP_AUD_BASE_MASK) != 0U) {
            DevCtx->AopBasePowered = FALSE;
        }
        if ((BitMask & APPLE_EL2_AOP_AUD_BIT_HPAI) != 0U) {
            DevCtx->AopMicPowered = FALSE;
        }
        ExReleaseFastMutex(&DevCtx->El2AopPowerLock);
        return FALSE;
    }

    ULONG cleanBits = BitMask & 0x0FU;
    ULONG newMask = Enable ? (DevCtx->El2AopAudioMask | cleanBits)
                           : (DevCtx->El2AopAudioMask & ~cleanBits);

    /* Clear powered flags under ISR locks BEFORE EL2 gates admac-base-ns / admac-leap-ns
     * so ISRs on any core can never touch a clock-gated ADMAC (prevents AXI bus freeze!). */
    if ((newMask & APPLE_EL2_AOP_AUD_BASE_MASK) == 0U) {
        if (DevCtx->AdmacInterrupt != NULL && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            DevCtx->AopBasePowered = FALSE;
            WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
        } else {
            DevCtx->AopBasePowered = FALSE;
        }
    }
    if ((newMask & APPLE_EL2_AOP_AUD_BIT_HPAI) == 0U) {
        if (DevCtx->AopInterrupt != NULL && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            DevCtx->AopMicPowered = FALSE;
            WdfInterruptReleaseLock(DevCtx->AopInterrupt);
        } else {
            DevCtx->AopMicPowered = FALSE;
        }
    }

    WRITE_REGISTER_ULONG(
        (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_AUDIO_CTRL_OFF),
        newMask);
    ULONG rb = READ_REGISTER_ULONG(
        (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_AUDIO_CTRL_OFF));
    ULONG activeMask = (rb >> 8) & 0x0FU;
    DevCtx->El2AopAudioMask = newMask;

    BOOLEAN baseActive = ((activeMask & APPLE_EL2_AOP_AUD_BASE_MASK) != 0U) ? TRUE : FALSE;
    BOOLEAN micActive  = ((activeMask & APPLE_EL2_AOP_AUD_BIT_HPAI) != 0U) ? TRUE : FALSE;

    if (DevCtx->AdmacInterrupt != NULL && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
        DevCtx->AopBasePowered = baseActive;
        WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
    } else {
        DevCtx->AopBasePowered = baseActive;
    }
    if (DevCtx->AopInterrupt != NULL && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        WdfInterruptAcquireLock(DevCtx->AopInterrupt);
        DevCtx->AopMicPowered = micActive;
        WdfInterruptReleaseLock(DevCtx->AopInterrupt);
    } else {
        DevCtx->AopMicPowered = micActive;
    }

    BOOLEAN ok = Enable
                     ? (((activeMask & cleanBits) == cleanBits) ? TRUE : FALSE)
                     : (((activeMask & cleanBits) == 0U) ? TRUE : FALSE);
    ExReleaseFastMutex(&DevCtx->El2AopPowerLock);
    return ok;
}

static BOOLEAN AppleAudio_SetEl2AopMicPower(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                            _In_ BOOLEAN Enable) {
    if (!DevCtx || !DevCtx->El2CtrlValid || DevCtx->El2CtrlVa == NULL) {
        if (DevCtx) {
            DevCtx->AopMicPowered = FALSE;
        }
        return FALSE;
    }

    if (DevCtx->El2AopAudioMode) {
        return AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_HPAI, Enable);
    }

    if (!Enable) {
        /* Clear AopMicPowered under AopInterrupt lock BEFORE EL2 gates 0x24A980000
         * so EvtAopInterruptIsr on any core can never touch a clock-gated ADMAC-AOP. */
        if (DevCtx->AopInterrupt != NULL && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            DevCtx->AopMicPowered = FALSE;
            WdfInterruptReleaseLock(DevCtx->AopInterrupt);
        } else {
            DevCtx->AopMicPowered = FALSE;
        }
        WRITE_REGISTER_ULONG(
            (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_MIC_CTRL_OFF),
            0U);
        return FALSE;
    }

    WRITE_REGISTER_ULONG(
        (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_MIC_CTRL_OFF),
        1U);
    ULONG rb = READ_REGISTER_ULONG(
        (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_MIC_CTRL_OFF));
    /* Bit 2 (0x04) = AOP_MIC_ACTIVE confirmed by EL2 hv_win_aop_mic_set_enabled(true) */
    BOOLEAN active = ((rb & (1U << 2)) != 0U) ? TRUE : FALSE;
    if (DevCtx->AopInterrupt != NULL && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        WdfInterruptAcquireLock(DevCtx->AopInterrupt);
        DevCtx->AopMicPowered = active;
        WdfInterruptReleaseLock(DevCtx->AopInterrupt);
    } else {
        DevCtx->AopMicPowered = active;
    }
    return active;
}

static PAPPLE_MMIO_BAR AppleAudio_SelectDirectI2cBar(PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx, uint8_t bus) {
    if (!DevCtx || !DevCtx->DirectI2cActive) {
        return NULL;
    }
    if (bus == 1U && DevCtx->I2c1Bar.Va != NULL) {
        return &DevCtx->I2c1Bar;
    }
    if (bus == 2U && DevCtx->I2c2Bar.Va != NULL) {
        return &DevCtx->I2c2Bar;
    }
    if ((bus == 3U || bus == 2U) && DevCtx->I2c3Bar.Va != NULL) {
        return &DevCtx->I2c3Bar;
    }
    return NULL;
}

static void AppleAudio_DelayUs(void *ctx, uint32_t us);

static apple_aud_status_t AppleAudio_SpbReadReg(void *ctx,
                                                uint8_t bus,
                                                uint8_t addr,
                                                uint8_t reg,
                                                uint8_t *val_out) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = (PAPPLE_AUDIO_DEVICE_CONTEXT)ctx;
    if (!devCtx || !val_out) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    uint32_t slot = 0U;
    if (!apple_audio_spb_resolve_slot(devCtx->SocProfile, bus, addr, &slot)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (slot < APPLE_AUDIO_MAX_I2C_TARGETS &&
        devCtx->I2cTargetOpen[slot] &&
        devCtx->I2cTargets[slot] != NULL) {
        WDFIOTARGET target = devCtx->I2cTargets[slot];

        SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
        SPB_TRANSFER_LIST_INIT(&seq.List, 2);
        seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionToDevice, 0, &reg, sizeof(reg));
        seq.List.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionFromDevice, 0, val_out, sizeof(*val_out));

        WDF_MEMORY_DESCRIPTOR desc;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, &seq, sizeof(seq));

        WDF_REQUEST_SEND_OPTIONS opts;
        WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(200));

        NTSTATUS status = WdfIoTargetSendIoctlSynchronously(
            target, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &desc, NULL, &opts, NULL);
        return NT_SUCCESS(status) ? APPLE_AUD_OK : APPLE_AUD_ERR_IO;
    }

    PAPPLE_MMIO_BAR i2cBar = AppleAudio_SelectDirectI2cBar(devCtx, bus);
    if (i2cBar != NULL) {
        apple_mmio_ops_t mmio = { i2cBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        (void)KeWaitForSingleObject(&devCtx->I2cMutex, Executive, KernelMode, FALSE, NULL);
        apple_aud_status_t st = apple_pasemi_i2c_xfer_read(
            &mmio, AppleAudio_DelayUs, devCtx, addr, &reg, 1U, val_out);
        KeReleaseMutex(&devCtx->I2cMutex, FALSE);
        return st;
    }
    return APPLE_AUD_ERR_NOT_READY;
}

static apple_aud_status_t AppleAudio_SpbWriteReg(void *ctx,
                                                 uint8_t bus,
                                                 uint8_t addr,
                                                 uint8_t reg,
                                                 uint8_t val) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = (PAPPLE_AUDIO_DEVICE_CONTEXT)ctx;
    if (!devCtx) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    uint32_t slot = 0U;
    if (!apple_audio_spb_resolve_slot(devCtx->SocProfile, bus, addr, &slot)) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (slot < APPLE_AUDIO_MAX_I2C_TARGETS &&
        devCtx->I2cTargetOpen[slot] &&
        devCtx->I2cTargets[slot] != NULL) {
        WDFIOTARGET target = devCtx->I2cTargets[slot];

        UCHAR buf[2] = { reg, val };
        WDF_MEMORY_DESCRIPTOR desc;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, buf, sizeof(buf));

        WDF_REQUEST_SEND_OPTIONS opts;
        WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(200));

        NTSTATUS status = WdfIoTargetSendWriteSynchronously(target, NULL, &desc, NULL, &opts, NULL);
        return NT_SUCCESS(status) ? APPLE_AUD_OK : APPLE_AUD_ERR_IO;
    }

    PAPPLE_MMIO_BAR i2cBar = AppleAudio_SelectDirectI2cBar(devCtx, bus);
    if (i2cBar != NULL) {
        apple_mmio_ops_t mmio = { i2cBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        uint8_t payload[2] = { reg, val };
        (void)KeWaitForSingleObject(&devCtx->I2cMutex, Executive, KernelMode, FALSE, NULL);
        apple_aud_status_t st = apple_pasemi_i2c_xfer_write(
            &mmio, AppleAudio_DelayUs, devCtx, addr, payload, 2U);
        KeReleaseMutex(&devCtx->I2cMutex, FALSE);
        return st;
    }
    return APPLE_AUD_ERR_NOT_READY;
}

static apple_aud_status_t AppleAudio_SpbReadReg16(void *ctx,
                                                  uint8_t bus,
                                                  uint8_t addr,
                                                  uint16_t reg16,
                                                  uint8_t *val_out) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = (PAPPLE_AUDIO_DEVICE_CONTEXT)ctx;
    if (!devCtx || !val_out || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    uint8_t reg_be[2] = { (uint8_t)(reg16 >> 8), (uint8_t)(reg16 & 0xFFU) };
    uint32_t slot = 0U;
    if (apple_audio_spb_resolve_slot(devCtx->SocProfile, bus, addr, &slot) &&
        slot < APPLE_AUDIO_MAX_I2C_TARGETS &&
        devCtx->I2cTargetOpen[slot] &&
        devCtx->I2cTargets[slot] != NULL) {
        WDFIOTARGET target = devCtx->I2cTargets[slot];

        SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
        SPB_TRANSFER_LIST_INIT(&seq.List, 2);
        seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionToDevice, 0, reg_be, sizeof(reg_be));
        seq.List.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionFromDevice, 0, val_out, sizeof(*val_out));

        WDF_MEMORY_DESCRIPTOR desc;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, &seq, sizeof(seq));

        WDF_REQUEST_SEND_OPTIONS opts;
        WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(200));

        NTSTATUS status = WdfIoTargetSendIoctlSynchronously(
            target, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &desc, NULL, &opts, NULL);
        return NT_SUCCESS(status) ? APPLE_AUD_OK : APPLE_AUD_ERR_IO;
    }

    PAPPLE_MMIO_BAR i2cBar = AppleAudio_SelectDirectI2cBar(devCtx, bus);
    if (i2cBar != NULL) {
        apple_mmio_ops_t mmio = { i2cBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        (void)KeWaitForSingleObject(&devCtx->I2cMutex, Executive, KernelMode, FALSE, NULL);
        apple_aud_status_t st = apple_pasemi_i2c_xfer_read(
            &mmio, AppleAudio_DelayUs, devCtx, addr, reg_be, 2U, val_out);
        KeReleaseMutex(&devCtx->I2cMutex, FALSE);
        return st;
    }
    return APPLE_AUD_ERR_NOT_READY;
}

static apple_aud_status_t AppleAudio_SpbWriteReg16(void *ctx,
                                                   uint8_t bus,
                                                   uint8_t addr,
                                                   uint16_t reg16,
                                                   uint8_t val) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = (PAPPLE_AUDIO_DEVICE_CONTEXT)ctx;
    if (!devCtx || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    uint8_t payload[3] = { (uint8_t)(reg16 >> 8), (uint8_t)(reg16 & 0xFFU), val };
    uint32_t slot = 0U;
    if (apple_audio_spb_resolve_slot(devCtx->SocProfile, bus, addr, &slot) &&
        slot < APPLE_AUDIO_MAX_I2C_TARGETS &&
        devCtx->I2cTargetOpen[slot] &&
        devCtx->I2cTargets[slot] != NULL) {
        WDFIOTARGET target = devCtx->I2cTargets[slot];

        WDF_MEMORY_DESCRIPTOR desc;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, payload, sizeof(payload));

        WDF_REQUEST_SEND_OPTIONS opts;
        WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(200));

        NTSTATUS status = WdfIoTargetSendWriteSynchronously(target, NULL, &desc, NULL, &opts, NULL);
        return NT_SUCCESS(status) ? APPLE_AUD_OK : APPLE_AUD_ERR_IO;
    }

    PAPPLE_MMIO_BAR i2cBar = AppleAudio_SelectDirectI2cBar(devCtx, bus);
    if (i2cBar != NULL) {
        apple_mmio_ops_t mmio = { i2cBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        (void)KeWaitForSingleObject(&devCtx->I2cMutex, Executive, KernelMode, FALSE, NULL);
        apple_aud_status_t st = apple_pasemi_i2c_xfer_write(
            &mmio, AppleAudio_DelayUs, devCtx, addr, payload, 3U);
        KeReleaseMutex(&devCtx->I2cMutex, FALSE);
        return st;
    }
    return APPLE_AUD_ERR_NOT_READY;
}

static VOID AppleAudio_CloseAllI2cTargets(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    for (ULONG i = 0; i < APPLE_AUDIO_MAX_I2C_TARGETS; ++i) {
        if (DevCtx->I2cTargets[i] != NULL) {
            if (DevCtx->I2cTargetOpen[i]) {
                WdfIoTargetClose(DevCtx->I2cTargets[i]);
                DevCtx->I2cTargetOpen[i] = FALSE;
            }
            WdfObjectDelete(DevCtx->I2cTargets[i]);
            DevCtx->I2cTargets[i] = NULL;
        }
        DevCtx->I2cTargetOpen[i] = FALSE;
        DevCtx->I2cConnectionIds[i].QuadPart = 0;
    }
    DevCtx->I2cConnectionCount = 0U;
    DevCtx->I2cTargetCount     = 0U;
}

static VOID AppleAudio_UnmapAllBars(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    if (DevCtx->El2CtrlVa != NULL) {
        if (DevCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, 0x0FU, FALSE);
        } else {
            (void)AppleAudio_SetEl2AopMicPower(DevCtx, FALSE);
        }
        MmUnmapIoSpace(DevCtx->El2CtrlVa, APPLE_EL2_SENSOR_CTRL_SIZE);
        DevCtx->El2CtrlVa       = NULL;
        DevCtx->El2CtrlValid    = FALSE;
        DevCtx->El2AopAudioMode = FALSE;
        DevCtx->El2AopAudioMask = 0U;
        DevCtx->AopBasePowered  = FALSE;
    }
    if (DevCtx->IopAscBar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->IopAscBar.Va, DevCtx->IopAscBar.Length);
        DevCtx->IopAscBar.Va     = NULL;
        DevCtx->IopAscBar.Length = 0U;
    }
    if (DevCtx->McaSwitchBar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->McaSwitchBar.Va, DevCtx->McaSwitchBar.Length);
        DevCtx->McaSwitchBar.Va     = NULL;
        DevCtx->McaSwitchBar.Length = 0U;
    }
    if (DevCtx->AopAdmacBar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->AopAdmacBar.Va, DevCtx->AopAdmacBar.Length);
        DevCtx->AopAdmacBar.Va     = NULL;
        DevCtx->AopAdmacBar.Length = 0U;
    }
    if (DevCtx->I2c3Bar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->I2c3Bar.Va, DevCtx->I2c3Bar.Length);
        DevCtx->I2c3Bar.Va     = NULL;
        DevCtx->I2c3Bar.Length = 0U;
    }
    if (DevCtx->I2c2Bar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->I2c2Bar.Va, DevCtx->I2c2Bar.Length);
        DevCtx->I2c2Bar.Va     = NULL;
        DevCtx->I2c2Bar.Length = 0U;
    }
    if (DevCtx->I2c1Bar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->I2c1Bar.Va, DevCtx->I2c1Bar.Length);
        DevCtx->I2c1Bar.Va     = NULL;
        DevCtx->I2c1Bar.Length = 0U;
    }
    if (DevCtx->McaBar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->McaBar.Va, DevCtx->McaBar.Length);
        DevCtx->McaBar.Va     = NULL;
        DevCtx->McaBar.Length = 0U;
    }
    if (DevCtx->AdmacBar.Va != NULL) {
        MmUnmapIoSpace(DevCtx->AdmacBar.Va, DevCtx->AdmacBar.Length);
        DevCtx->AdmacBar.Va     = NULL;
        DevCtx->AdmacBar.Length = 0U;
    }
    DevCtx->AopAdmacReady   = FALSE;
    DevCtx->IopAudioReady   = FALSE;
    DevCtx->DirectI2cActive = FALSE;
}

static uint32_t AppleAudio_OpenSpbI2cTargets(_In_ WDFDEVICE Device,
                                             _In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    DECLARE_UNICODE_STRING_SIZE(rhPath, RESOURCE_HUB_PATH_SIZE);
    uint32_t openMask = 0U;
    ULONG connCount = DevCtx->I2cConnectionCount;
    if (connCount > APPLE_AUDIO_MAX_I2C_TARGETS) {
        connCount = APPLE_AUDIO_MAX_I2C_TARGETS;
    }

    for (ULONG i = 0; i < connCount; ++i) {
        rhPath.Length = 0;
        NTSTATUS pathSt = RESOURCE_HUB_CREATE_PATH_FROM_ID(
            &rhPath,
            DevCtx->I2cConnectionIds[i].LowPart,
            DevCtx->I2cConnectionIds[i].HighPart);
        if (!NT_SUCCESS(pathSt)) {
            continue;
        }

        WDF_OBJECT_ATTRIBUTES tgtAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&tgtAttrs);
        tgtAttrs.ParentObject = Device;

        WDFIOTARGET target = NULL;
        NTSTATUS createSt = WdfIoTargetCreate(Device, &tgtAttrs, &target);
        if (!NT_SUCCESS(createSt) || target == NULL) {
            continue;
        }

        WDF_IO_TARGET_OPEN_PARAMS openParams;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
            &openParams,
            &rhPath,
            GENERIC_READ | GENERIC_WRITE);
        openParams.ShareAccess       = 0;
        openParams.CreateDisposition = FILE_OPEN;
        openParams.FileAttributes    = FILE_ATTRIBUTE_NORMAL;

        NTSTATUS openSt = WdfIoTargetOpen(target, &openParams);
        if (!NT_SUCCESS(openSt)) {
            WdfObjectDelete(target);
            continue;
        }

        DevCtx->I2cTargets[i]    = target;
        DevCtx->I2cTargetOpen[i] = TRUE;
        DevCtx->I2cTargetCount++;
        openMask |= (1U << i);
    }

    return openMask;
}

static void AppleAudio_DelayUs(void *ctx, uint32_t us) {
    UNREFERENCED_PARAMETER(ctx);
    if (us == 0U) {
        return;
    }
    /* Yield CPU cleanly at PASSIVE_LEVEL for delays >= 500 us so I2C codec
     * ramps/resets never burn CPU cycles or cause cursor micro-stutter. */
    if (us >= 500U && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)us * 10LL);
        (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
        return;
    }
    /* WDK rule: keep individual KeStallExecutionProcessor slices <= 50 us */
    while (us > 0U) {
        ULONG slice = (us > 50U) ? 50U : us;
        KeStallExecutionProcessor(slice);
        us -= slice;
    }
}

static VOID AppleAudio_InitDefaultVolMuteStates(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    (void)apple_audio_vol_mute_init(&DevCtx->SpeakerVolMute,
                                    APPLE_AUDIO_RENDER_VOL_MIN,
                                    APPLE_AUDIO_RENDER_VOL_MAX,
                                    APPLE_AUDIO_VOL_STEP,
                                    APPLE_AUDIO_MAX_VOL_CHANNELS,
                                    APPLE_AUDIO_RENDER_VOL_DEF,
                                    false);
    (void)apple_audio_vol_mute_init(&DevCtx->HeadphoneVolMute,
                                    APPLE_AUDIO_RENDER_VOL_MIN,
                                    APPLE_AUDIO_RENDER_VOL_MAX,
                                    APPLE_AUDIO_VOL_STEP,
                                    APPLE_AUDIO_MAX_VOL_CHANNELS,
                                    APPLE_AUDIO_HP_VOL_DEF,
                                    false);
    (void)apple_audio_vol_mute_init(&DevCtx->CaptureVolMute,
                                    APPLE_AUDIO_CAPTURE_VOL_MIN,
                                    APPLE_AUDIO_CAPTURE_VOL_MAX,
                                    APPLE_AUDIO_VOL_STEP,
                                    APPLE_AUDIO_MAX_VOL_CHANNELS,
                                    0,
                                    false);
    (void)apple_audio_vol_mute_init(&DevCtx->HdmiVolMute,
                                    APPLE_AUDIO_RENDER_VOL_MIN,
                                    APPLE_AUDIO_RENDER_VOL_MAX,
                                    APPLE_AUDIO_VOL_STEP,
                                    APPLE_AUDIO_MAX_VOL_CHANNELS,
                                    APPLE_AUDIO_RENDER_VOL_DEF,
                                    false);

    DevCtx->MutedByUser             = FALSE;
    DevCtx->VolumeDbScaled          = APPLE_AUDIO_RENDER_VOL_DEF;
    DevCtx->HeadphoneMutedByUser    = FALSE;
    DevCtx->HeadphoneVolumeDbScaled = APPLE_AUDIO_HP_VOL_DEF;
    DevCtx->CaptureMutedByUser      = FALSE;
    DevCtx->CaptureVolumeDbScaled   = 0;
    DevCtx->HdmiMutedByUser         = FALSE;
    DevCtx->HdmiVolumeDbScaled      = APPLE_AUDIO_RENDER_VOL_DEF;
}

/* ==========================================================================
 * Unified Speaker Amp Dispatchers (SN012776 + TAS5770L, Q31 Fail-Closed)
 * ========================================================================== */

static BOOLEAN AppleAudio_SpeakerIsEmergencyMuted(_In_ const APPLE_AUDIO_DEVICE_CONTEXT *DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        return (DevCtx->Tas5770lAmps.emergency_muted || DevCtx->SpeakerAmps.emergency_muted)
                   ? TRUE
                   : FALSE;
    }
    return DevCtx->SpeakerAmps.emergency_muted ? TRUE : FALSE;
}

static ULONG AppleAudio_SpeakerAmpCount(_In_ const APPLE_AUDIO_DEVICE_CONTEXT *DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        return DevCtx->Tas5770lAmps.amp_count;
    }
    return DevCtx->SpeakerAmps.amp_count;
}

static BOOLEAN AppleAudio_SpeakerAnyAmpMuted(_In_ const APPLE_AUDIO_DEVICE_CONTEXT *DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        for (uint32_t i = 0U; i < DevCtx->Tas5770lAmps.amp_count; ++i) {
            if (DevCtx->Tas5770lAmps.amps[i].muted) {
                return TRUE;
            }
        }
        return FALSE;
    }
    for (uint32_t i = 0U; i < DevCtx->SpeakerAmps.amp_count; ++i) {
        if (DevCtx->SpeakerAmps.amps[i].muted) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN AppleAudio_SpeakerIsAllMuted(_In_ const APPLE_AUDIO_DEVICE_CONTEXT *DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        for (uint32_t i = 0U; i < DevCtx->Tas5770lAmps.amp_count; ++i) {
            if (!DevCtx->Tas5770lAmps.amps[i].muted) {
                return FALSE;
            }
        }
        return TRUE;
    }
    for (uint32_t i = 0U; i < DevCtx->SpeakerAmps.amp_count; ++i) {
        if (!DevCtx->SpeakerAmps.amps[i].muted) {
            return FALSE;
        }
    }
    return TRUE;
}

static apple_aud_status_t AppleAudio_SpeakerSoftStart(_Inout_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                                      _In_ uint8_t targetDvc) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        return apple_tas5770l_soft_start(&DevCtx->Tas5770lAmps, targetDvc);
    }
    return apple_sn012776_soft_start(&DevCtx->SpeakerAmps, targetDvc);
}

static apple_aud_status_t AppleAudio_SpeakerSoftMuteAll(_Inout_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        return apple_tas5770l_soft_mute_all(&DevCtx->Tas5770lAmps);
    }
    return apple_sn012776_soft_mute_all(&DevCtx->SpeakerAmps);
}

static apple_aud_status_t AppleAudio_SpeakerShutdownAll(_Inout_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        return apple_tas5770l_shutdown_all(&DevCtx->Tas5770lAmps);
    }
    return apple_sn012776_shutdown_all(&DevCtx->SpeakerAmps);
}

static apple_aud_status_t AppleAudio_SpeakerClearEmergencyMute(_Inout_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        apple_aud_status_t st = apple_tas5770l_clear_emergency_mute(&DevCtx->Tas5770lAmps);
        if (st == APPLE_AUD_OK) {
            DevCtx->SpeakerAmps.emergency_muted = false;
        }
        return st;
    }
    return apple_sn012776_clear_emergency_mute(&DevCtx->SpeakerAmps);
}

static VOID AppleAudio_SpeakerReadDiagBytes(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                            _In_ ULONG Index,
                                            _Out_ uint8_t *RevOut,
                                            _Out_ uint8_t *PwrOut) {
    *RevOut = 0U;
    *PwrOut = 0xFFU;
    if (DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        if (Index < DevCtx->Tas5770lAmps.amp_count) {
            *RevOut = DevCtx->Tas5770lAmps.amps[Index].rev_id;
            if (DevCtx->Tas5770lAmps.amps[Index].initialized) {
                if (apple_tas5770l_read_pwr_ctrl(&DevCtx->Tas5770lAmps, Index, PwrOut) != APPLE_AUD_OK) {
                    *PwrOut = DevCtx->Tas5770lAmps.amps[Index].pwr_ctrl;
                }
            }
        }
        return;
    }
    if (Index < DevCtx->SpeakerAmps.amp_count) {
        *RevOut = DevCtx->SpeakerAmps.amps[Index].rev_id;
        if (DevCtx->SpeakerAmps.amps[Index].initialized) {
            if (apple_sn012776_read_pwr_ctrl(&DevCtx->SpeakerAmps, Index, PwrOut) != APPLE_AUD_OK) {
                *PwrOut = DevCtx->SpeakerAmps.amps[Index].pwr_ctrl;
            }
        }
    }
}

/* Passive-level work item that executes synchronous SPB I2C emergency mute
 * when triggered from an elevated IRQL (e.g. SetRenderPacket at DISPATCH_LEVEL).
 */
VOID AppleAudio_EvtEmergencyMuteWorkItem(_In_ WDFWORKITEM WorkItem) {
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);
    if (!devCtx) {
        return;
    }
    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    if (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
        apple_tas5770l_dsp_emergency_mute_cb(&devCtx->Tas5770lAmps, SPEAKER_TRIP_AMP_FAULT);
    } else {
        (void)apple_sn012776_emergency_mute_all(&devCtx->SpeakerAmps);
    }
    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
}

/* CRITICAL SAFETY CALLBACK:
 * Invoked immediately by apple_speaker_dsp on OVER_TEMP, DC_FAULT, or AMP_FAULT.
 * Commands emergency hardware mute across ALL SN012776 / TAS5770L speaker amplifiers.
 */
static void AppleAudio_EmergencyMuteCallback(void *ctx, uint32_t trip_flags) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = (PAPPLE_AUDIO_DEVICE_CONTEXT)ctx;
    if (!devCtx) {
        return;
    }

    /* Immediately latch software emergency mute state regardless of IRQL */
    devCtx->SpeakerAmps.emergency_muted = true;
    for (uint32_t i = 0; i < devCtx->SpeakerAmps.amp_count; ++i) {
        devCtx->SpeakerAmps.amps[i].muted = true;
        devCtx->SpeakerAmps.amps[i].emergency_latched = true;
        devCtx->SpeakerAmps.amps[i].dvc_attenuation = SN012776_DVC_MUTE;
    }
    devCtx->Tas5770lAmps.emergency_muted = true;
    for (uint32_t i = 0; i < devCtx->Tas5770lAmps.amp_count; ++i) {
        devCtx->Tas5770lAmps.amps[i].muted = true;
        devCtx->Tas5770lAmps.amps[i].emergency_latched = true;
        devCtx->Tas5770lAmps.amps[i].dvc_attenuation = TAS5770L_DVC_MUTE;
    }

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        if (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
            apple_tas5770l_dsp_emergency_mute_cb(&devCtx->Tas5770lAmps, trip_flags);
        } else {
            (void)apple_sn012776_emergency_mute_all(&devCtx->SpeakerAmps);
        }
    } else if (devCtx->EmergencyMuteWorkItem != NULL) {
        WdfWorkItemEnqueue(devCtx->EmergencyMuteWorkItem);
    }
}

/* ==========================================================================
 * Endpoint Switching Helpers
 *   - Output:  Speakers (SN012776 MCA0 TX) <-> Headphones (CS42L84 MCA2 TX)
 *   - Capture: Built-in 3-Mic AOP (admac-aop-audio RX ch 1) <-> TRRS Mic (admac-sio MCA2 RX)
 * ========================================================================== */

static uint8_t AppleAudio_HeadphoneVolCodeFromState(_In_ const apple_audio_vol_mute_state_t *VolState,
                                                    _In_ BOOLEAN ApplyHeadroom) {
    if (VolState == NULL || apple_audio_vol_is_all_muted(VolState)) {
        return CS42L84_HP_VOL_MUTE;
    }
    int32_t masterDb = APPLE_AUDIO_RENDER_VOL_MIN;
    bool anyUnmuted = false;
    for (uint32_t c = 0U; c < VolState->num_channels && c < APPLE_AUDIO_MAX_VOL_CHANNELS; ++c) {
        if (!VolState->muted[c]) {
            if (!anyUnmuted || VolState->level_db_q16[c] > masterDb) {
                masterDb = VolState->level_db_q16[c];
            }
            anyUnmuted = true;
        }
    }
    return apple_cs42l84_vol_code_from_db_q16(
        masterDb,
        APPLE_AUDIO_RENDER_VOL_MIN,
        APPLE_AUDIO_VOL_STEP,
        !anyUnmuted,
        ApplyHeadroom ? true : false);
}

static VOID AppleAudio_ClearAdmacChanSwStateLocked(_Inout_ apple_admac_t *Admac,
                                                   _In_ apple_admac_dir_t Dir,
                                                   _In_ ULONG Ch) {
    if (Admac == NULL || Ch >= ADMAC_MAX_CHANNELS) {
        return;
    }
    apple_admac_chan_t *c = (Dir == ADMAC_DIR_TX) ? &Admac->tx[Ch] : &Admac->rx[Ch];
    c->running          = false;
    c->in_flight        = 0U;
    c->configured       = false;
    c->submitted_offset = 0U;
    c->completed_offset = 0U;
}

static VOID AppleAudio_ClearAllAdmacSwStateLocked(_Inout_ apple_admac_t *Admac) {
    if (Admac == NULL) {
        return;
    }
    for (ULONG ch = 0U; ch < ADMAC_MAX_CHANNELS; ++ch) {
        AppleAudio_ClearAdmacChanSwStateLocked(Admac, ADMAC_DIR_TX, ch);
        AppleAudio_ClearAdmacChanSwStateLocked(Admac, ADMAC_DIR_RX, ch);
    }
}

static uint8_t AppleAudio_ReadHeadphoneVolCodeLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                                     _In_ BOOLEAN ApplyHeadroom) {
    KIRQL hpIrql;
    KeAcquireSpinLock(&DevCtx->HeadphoneVolLock, &hpIrql);
    uint8_t code = AppleAudio_HeadphoneVolCodeFromState(&DevCtx->HeadphoneVolMute, ApplyHeadroom);
    KeReleaseSpinLock(&DevCtx->HeadphoneVolLock, hpIrql);
    return code;
}

/* Caller MUST hold DevCtx->CodecStateMutex at PASSIVE_LEVEL! */
static void AppleAudio_SwitchOutputRouteLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                               _In_ apple_audio_route_t NewRoute) {
    if (DevCtx->ActiveRoute == NewRoute) {
        return;
    }

    DevCtx->ActiveRoute = NewRoute;
    if (NewRoute == APPLE_ROUTE_HEADPHONE) {
        /* 3.5mm headphones plugged in: smoothly soft-mute internal SN012776 speakers,
         * stop MCA speaker clocks, and stop ADMAC TX under HardwareLock + AdmacInterrupt
         * BEFORE gating EL2 SPKR so Admac.tx[spkCh].running is never orphaned TRUE!
         */
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        if (DevCtx->SpeakerAmpsReady) {
            (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
        }
        (void)apple_mca_stop_tx(&DevCtx->Mca, MCA_CLUSTER_SPEAKER);

        {
            KIRQL oldIrql;
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            ULONG spkCh = (DevCtx->ActiveRenderStream != NULL &&
                           DevCtx->ActiveRenderStream->AdmacChannel < ADMAC_MAX_CHANNELS)
                              ? DevCtx->ActiveRenderStream->AdmacChannel
                              : APPLE_T8112_ADMAC_SPK_TX_CH;
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            if ((!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) &&
                DevCtx->Admac.mmio.read32 != NULL) {
                (void)apple_admac_stop(&DevCtx->Admac, ADMAC_DIR_TX, spkCh);
                DevCtx->Admac.tx[spkCh].configured = false;
            } else {
                AppleAudio_ClearAdmacChanSwStateLocked(&DevCtx->Admac, ADMAC_DIR_TX, spkCh);
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        if (DevCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, FALSE);
        }

        BOOLEAN hpStreamRunning = FALSE;
        ULONG hpRate = DevCtx->SampleRateHz;
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
        if (DevCtx->ActiveHeadphoneStream != NULL &&
            DevCtx->ActiveHeadphoneStream->Running) {
            hpStreamRunning = TRUE;
            hpRate = DevCtx->ActiveHeadphoneStream->SampleRateHz;
        }
        KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        if (hpStreamRunning) {
            BOOLEAN coutOk = TRUE;
            if (DevCtx->El2AopAudioMode) {
                coutOk = AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_COUT, TRUE);
            }
            if (coutOk) {
                (void)apple_mca_prepare_tx(&DevCtx->Mca, MCA_CLUSTER_HEADPHONE);
                if (DevCtx->HeadphoneCodecReady) {
                    DevCtx->HeadphoneCodec.target_vol = AppleAudio_ReadHeadphoneVolCodeLocked(
                        DevCtx, DevCtx->HeadphoneCodec.uses_16bit_regs ? TRUE : FALSE);
                    uint32_t hpBclk = DevCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz;
                    (void)apple_cs42l84_start_playback(&DevCtx->HeadphoneCodec, hpRate, hpBclk);
                    InterlockedExchange(&DevCtx->Cs42DiagDirty, 1);
                }
                /* Reconfigure & restart ADMAC TX for already-running headphone stream
                 * AFTER powering COUT and BEFORE enabling MCA TX SERDES! */
                apple_aud_status_t admacSt = APPLE_AUD_ERR_NOT_READY;
                KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
                PAPPLE_STREAM_CONTEXT hpCtx = DevCtx->ActiveHeadphoneStream;
                if (hpCtx != NULL && hpCtx->Running &&
                    hpCtx->DmaPa.QuadPart != 0 && hpCtx->DmaBufferBytes > 0U && hpCtx->PeriodBytes > 0U &&
                    hpCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
                    if (hpCtx->UseIopAudio && DevCtx->Admac.mmio.read32 == NULL) {
                        admacSt = APPLE_AUD_OK;
                    } else if (!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) {
                        uint32_t frameWords = (hpCtx->DmaChannels > 0U) ? hpCtx->DmaChannels : 2U;
                        if (DevCtx->AdmacInterrupt != NULL) {
                            WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
                        }
                        admacSt = apple_admac_configure_cyclic(
                            &DevCtx->Admac,
                            ADMAC_DIR_TX,
                            hpCtx->AdmacChannel,
                            (uint64_t)hpCtx->DmaPa.QuadPart,
                            hpCtx->DmaBufferBytes,
                            hpCtx->PeriodBytes,
                            32U,
                            frameWords);
                        if (admacSt == APPLE_AUD_OK) {
                            hpCtx->RunStartBytes = hpCtx->LastReportedTotalBytes;
                            hpCtx->AdmacBytesAtRunStart =
                                DevCtx->Admac.tx[hpCtx->AdmacChannel].total_bytes_completed;
                            admacSt = apple_admac_start(&DevCtx->Admac, ADMAC_DIR_TX, hpCtx->AdmacChannel);
                        }
                        if (DevCtx->AdmacInterrupt != NULL) {
                            WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
                        }
                    }
                }
                KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
                if (admacSt == APPLE_AUD_OK) {
                    (void)apple_mca_enable_tx_serdes(&DevCtx->Mca, MCA_CLUSTER_HEADPHONE);
                }
            }
        }
    } else {
        /* 3.5mm headphones removed: stop CS42L84 DAC/PLL, stop MCA2 clocks, and stop
         * headphone ADMAC TX BEFORE gating EL2 COUT so Admac.tx[hpCh].running never
         * orphans TRUE across unplug/replug! */
        if (DevCtx->HeadphoneCodecReady) {
            (void)apple_cs42l84_stop_playback(&DevCtx->HeadphoneCodec);
        }
        (void)apple_mca_stop_tx(&DevCtx->Mca, MCA_CLUSTER_HEADPHONE);

        {
            KIRQL oldIrql;
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            ULONG hpCh = (DevCtx->ActiveHeadphoneStream != NULL &&
                          DevCtx->ActiveHeadphoneStream->AdmacChannel < ADMAC_MAX_CHANNELS)
                             ? DevCtx->ActiveHeadphoneStream->AdmacChannel
                             : apple_admac_headphone_tx_ch_for_soc(DevCtx->SocProfile);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            if ((!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) &&
                DevCtx->Admac.mmio.read32 != NULL) {
                (void)apple_admac_stop(&DevCtx->Admac, ADMAC_DIR_TX, hpCh);
                DevCtx->Admac.tx[hpCh].configured = false;
            } else {
                AppleAudio_ClearAdmacChanSwStateLocked(&DevCtx->Admac, ADMAC_DIR_TX, hpCh);
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        if (DevCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_COUT, FALSE);
        }

        BOOLEAN spkStreamRunning = FALSE;
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
        spkStreamRunning = (DevCtx->ActiveRenderStream != NULL &&
                            DevCtx->ActiveRenderStream->Running)
                               ? TRUE
                               : FALSE;
        KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

        BOOLEAN canResumeSpk = FALSE;
        if (spkStreamRunning &&
            DevCtx->SpeakerDspReady &&
            DevCtx->SpeakerAmpsReady &&
            !AppleAudio_SpeakerIsEmergencyMuted(DevCtx)) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            if (!apple_audio_vol_is_all_muted(&DevCtx->SpeakerVolMute) &&
                apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp) == SPEAKER_TRIP_NONE) {
                int32_t gainQ30 = apple_audio_vol_effective_gain_q30(&DevCtx->SpeakerVolMute);
                (void)apple_speaker_dsp_set_master_gain(&DevCtx->SpeakerDsp, gainQ30);
                (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, false);
                (void)apple_speaker_dsp_start_fade_in(&DevCtx->SpeakerDsp);
                canResumeSpk = TRUE;
            }
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        if (canResumeSpk) {
            BOOLEAN spkrOk = TRUE;
            if (DevCtx->El2AopAudioMode) {
                spkrOk = AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, TRUE);
            }
            if (!spkrOk) {
                KIRQL dspIrql;
                KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
                KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
            } else {
                (void)apple_mca_prepare_tx(&DevCtx->Mca, MCA_CLUSTER_SPEAKER);
                if (AppleAudio_SpeakerSoftStart(DevCtx, SN012776_DVC_DEFAULT_SAFE) != APPLE_AUD_OK) {
                    KIRQL dspIrql;
                    KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                    (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
                    KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
                    (void)apple_mca_stop_tx(&DevCtx->Mca, MCA_CLUSTER_SPEAKER);
                    if (DevCtx->El2AopAudioMode) {
                        (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, FALSE);
                    }
                } else {
                    /* Reconfigure & start ADMAC TX AFTER powering SPKR & soft-starting amps,
                     * and BEFORE enabling MCA TX SERDES! */
                    apple_aud_status_t admacSt = APPLE_AUD_ERR_NOT_READY;
                    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
                    PAPPLE_STREAM_CONTEXT spkCtx = DevCtx->ActiveRenderStream;
                    if (spkCtx != NULL && spkCtx->Running &&
                        spkCtx->DmaPa.QuadPart != 0 && spkCtx->DmaBufferBytes > 0U && spkCtx->PeriodBytes > 0U &&
                        spkCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
                        if (spkCtx->UseIopAudio && DevCtx->Admac.mmio.read32 == NULL) {
                            admacSt = APPLE_AUD_OK;
                        } else if (!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) {
                            uint32_t frameWords = (spkCtx->DmaChannels > 0U) ? spkCtx->DmaChannels : 2U;
                            if (DevCtx->AdmacInterrupt != NULL) {
                                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
                            }
                            admacSt = apple_admac_configure_cyclic(
                                &DevCtx->Admac,
                                ADMAC_DIR_TX,
                                spkCtx->AdmacChannel,
                                (uint64_t)spkCtx->DmaPa.QuadPart,
                                spkCtx->DmaBufferBytes,
                                spkCtx->PeriodBytes,
                                32U,
                                frameWords);
                            if (admacSt == APPLE_AUD_OK) {
                                spkCtx->RunStartBytes = spkCtx->LastReportedTotalBytes;
                                spkCtx->AdmacBytesAtRunStart =
                                    DevCtx->Admac.tx[spkCtx->AdmacChannel].total_bytes_completed;
                                admacSt = apple_admac_start(&DevCtx->Admac, ADMAC_DIR_TX, spkCtx->AdmacChannel);
                            }
                            if (DevCtx->AdmacInterrupt != NULL) {
                                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
                            }
                        }
                    }
                    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
                    if (admacSt == APPLE_AUD_OK) {
                        (void)apple_mca_enable_tx_serdes(&DevCtx->Mca, MCA_CLUSTER_SPEAKER);
                    } else {
                        KIRQL dspIrql;
                        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                        (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
                        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
                        (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
                        (void)apple_mca_stop_tx(&DevCtx->Mca, MCA_CLUSTER_SPEAKER);
                        if (DevCtx->El2AopAudioMode) {
                            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, FALSE);
                        }
                    }
                }
            }
        }
    }

    /* Notify Windows AudioSrv of real 3.5mm CS42L84 headphone jack presence change */
    if (DevCtx->HeadphoneJack != NULL) {
        AcxJackChangeStateNotification(DevCtx->HeadphoneJack);
    }
}

static BOOLEAN AppleAudio_El2CinReady(_In_ const APPLE_AUDIO_DEVICE_CONTEXT *DevCtx) {
    if (DevCtx == NULL || !DevCtx->El2AopAudioMode ||
        !DevCtx->El2CtrlValid || DevCtx->El2CtrlVa == NULL) {
        return FALSE;
    }
    ULONG audStat = READ_REGISTER_ULONG(
        (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_AUDIO_STATUS_OFF));
    ULONG audRdy    = audStat & 0x0FU;
    ULONG admacLive = (audStat >> 8) & 0x0FU;
    return ((audRdy & APPLE_EL2_AOP_AUD_BIT_CIN) != 0U &&
            (admacLive & APPLE_EL2_AOP_ADMAC_BASE_LIVE) != 0U)
               ? TRUE
               : FALSE;
}

static apple_audio_capture_route_t AppleAudio_ResolveCaptureRoute(
    _In_ const APPLE_AUDIO_DEVICE_CONTEXT *DevCtx,
    _In_ apple_audio_capture_route_t RequestedRoute) {
    if (DevCtx != NULL && DevCtx->El2AopAudioMode) {
        /* Gate TRRS headset mic capture on live EL2 'cin ' ready bit instead of
         * unconditionally forcing built-in DMIC on M4! Fall back cleanly to DMIC
         * only when EL2 AOPAudioService reports 'cin ' unavailable. */
        if (RequestedRoute == APPLE_AUD_CAP_HEADSET_MIC && !AppleAudio_El2CinReady(DevCtx)) {
            return DevCtx->AopAdmacReady ? APPLE_AUD_CAP_DMIC : RequestedRoute;
        }
    }
    return RequestedRoute;
}

/* Caller MUST hold DevCtx->CodecStateMutex at PASSIVE_LEVEL! */
static void AppleAudio_SwitchCaptureRouteLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                                _In_ apple_audio_capture_route_t NewRoute) {
    NewRoute = AppleAudio_ResolveCaptureRoute(DevCtx, NewRoute);
    if (DevCtx->ActiveCaptureRoute == NewRoute) {
        return;
    }

    DevCtx->ActiveCaptureRoute = NewRoute;
    BOOLEAN wantAop = (NewRoute == APPLE_AUD_CAP_DMIC && DevCtx->AopAdmacReady) ? TRUE : FALSE;
    ULONG newAdmacCh = wantAop
                           ? apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile)
                           : ((NewRoute == APPLE_AUD_CAP_HEADSET_MIC)
                                  ? apple_admac_headset_rx_ch_for_soc(DevCtx->SocProfile)
                                  : MCA_CLUSTER_DMIC);
    ULONG newDmaCh = wantAop ? APPLE_AUDIO_MAX_DMIC_CH : 2U;

    /* 1. Stop previous capture ADMAC engine safely under HardwareLock -> CaptureDspLock */
    KIRQL oldIrql;
    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
    PAPPLE_STREAM_CONTEXT sCtx = DevCtx->ActiveCaptureStream;
    BOOLEAN wasRunning = (sCtx != NULL) ? sCtx->Running : FALSE;
    BOOLEAN oldUseAop  = (sCtx != NULL) ? sCtx->UseAopAdmac : FALSE;
    ULONG   oldCh      = (sCtx != NULL) ? sCtx->AdmacChannel : 0U;

    if (sCtx != NULL) {
        if (oldUseAop) {
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            if (DevCtx->AopMicPowered && DevCtx->AdmacAop.mmio.read32 != NULL) {
                (void)apple_admac_stop(&DevCtx->AdmacAop, ADMAC_DIR_RX, oldCh);
                DevCtx->AdmacAop.rx[oldCh].configured = false;
            } else {
                AppleAudio_ClearAdmacChanSwStateLocked(&DevCtx->AdmacAop, ADMAC_DIR_RX, oldCh);
            }
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
        } else {
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            if ((!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) &&
                DevCtx->Admac.mmio.read32 != NULL) {
                (void)apple_admac_stop(&DevCtx->Admac, ADMAC_DIR_RX, oldCh);
                DevCtx->Admac.rx[oldCh].configured = false;
            } else {
                AppleAudio_ClearAdmacChanSwStateLocked(&DevCtx->Admac, ADMAC_DIR_RX, oldCh);
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
        }

        /* Serialize capture stream format/route mutation and beamformer reset against
         * concurrent DPC materialization (HardwareLock -> CaptureDspLock order). */
        KIRQL capIrql;
        KeAcquireSpinLock(&DevCtx->CaptureDspLock, &capIrql);
        sCtx->UseAopAdmac  = wantAop;
        sCtx->AdmacChannel = newAdmacCh;
        sCtx->DmaChannels  = newDmaCh;
        if (sCtx->HostBlockAlign > 0U && sCtx->HostPacketBytes > 0U && sCtx->DmaBufferBytes > 0U) {
            ULONG framesPerPkt = sCtx->HostPacketBytes / sCtx->HostBlockAlign;
            ULONG newPktDma    = framesPerPkt * newDmaCh * (ULONG)sizeof(int32_t);
            if (newPktDma > 0U && newPktDma <= sCtx->DmaBufferBytes) {
                sCtx->PacketDmaBytes = newPktDma;
                if ((newPktDma & 63U) == 0U && (sCtx->DmaBufferBytes % newPktDma) == 0U) {
                    sCtx->PeriodBytes      = newPktDma;
                    sCtx->DmaPeriodCount   = sCtx->DmaBufferBytes / newPktDma;
                    sCtx->ExactPeriodMatch = TRUE;
                } else {
                    ULONG fbPeriod = 480U * newDmaCh * (ULONG)sizeof(int32_t);
                    if (fbPeriod > 0U && (fbPeriod & 63U) == 0U &&
                        (sCtx->DmaBufferBytes % fbPeriod) == 0U) {
                        sCtx->PeriodBytes    = fbPeriod;
                        sCtx->DmaPeriodCount = sCtx->DmaBufferBytes / fbPeriod;
                    }
                    sCtx->ExactPeriodMatch = FALSE;
                }
            }
            sCtx->RunStartPacket                = sCtx->CompletedPacketCount;
            sCtx->NextCaptureReadPacket         = sCtx->CompletedPacketCount;
            sCtx->LastMaterializedCapturePacket = 0ULL;
            sCtx->HasMaterializedCapture        = FALSE;
            RtlZeroMemory(sCtx->HasCapturePacketStartQpc, sizeof(sCtx->HasCapturePacketStartQpc));
            sCtx->RunStartBytes                 = sCtx->CompletedPacketCount * (ULONGLONG)sCtx->PacketDmaBytes;
            sCtx->AdmacBytesAtRunStart          = 0ULL;
            sCtx->LastReportedTotalBytes        = sCtx->RunStartBytes;
        }
        if (wantAop) {
            apple_aop_beamformer_reset(&DevCtx->AopBeamformer);
        }
        KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);
    }
    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

    /* 2. Power EL2 AOP mic & MCA RX clusters BEFORE touching 0x24A980000!
     * On real M2 silicon, touching admac-aop-audio while AOP 'hpai' is idle raises SError. */
    BOOLEAN aopNowPowered = FALSE;
    if (wasRunning && wantAop) {
        if (DevCtx->HeadphoneCodecReady &&
            (DevCtx->HeadphoneCodec.stream_use & CS42L84_STREAM_CAPTURE) != 0U) {
            (void)apple_cs42l84_stop_capture(&DevCtx->HeadphoneCodec);
        }
        (void)apple_mca_stop_rx(&DevCtx->Mca, MCA_CLUSTER_HEADPHONE);
        (void)apple_mca_stop_rx(&DevCtx->Mca, MCA_CLUSTER_DMIC);
        if (DevCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_CIN, FALSE);
        }
        aopNowPowered = AppleAudio_SetEl2AopMicPower(DevCtx, TRUE);
    } else {
        if (DevCtx->AopMicPowered) {
            (void)AppleAudio_SetEl2AopMicPower(DevCtx, FALSE);
        }
        if (wasRunning && !wantAop) {
            if (DevCtx->El2AopAudioMode) {
                (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_CIN, TRUE);
            }
            uint32_t rxCluster = (NewRoute == APPLE_AUD_CAP_HEADSET_MIC)
                                     ? MCA_CLUSTER_HEADPHONE
                                     : MCA_CLUSTER_DMIC;
            (void)apple_mca_start_rx(&DevCtx->Mca, rxCluster);
            if (NewRoute == APPLE_AUD_CAP_HEADSET_MIC && DevCtx->HeadphoneCodecReady) {
                uint32_t hpBclk = DevCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz;
                (void)apple_cs42l84_start_capture(&DevCtx->HeadphoneCodec, DevCtx->SampleRateHz, hpBclk);
            }
        }
    }

    /* 3. Reconfigure & restart new capture ADMAC engine safely */
    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
    sCtx = DevCtx->ActiveCaptureStream;
    if (sCtx != NULL && sCtx->DmaPa.QuadPart != 0 && sCtx->DmaBufferBytes > 0U && sCtx->PeriodBytes > 0U) {
        if (sCtx->DmaVa != NULL) {
            AppleAudio_ZeroUncachedDma(sCtx->DmaVa, sCtx->DmaBufferBytes);
        }
        if (wantAop) {
            /* Only configure/start AdmacAop when AOP 'hpai' is verified powered on! */
            if (wasRunning && aopNowPowered && DevCtx->AopMicPowered) {
                if (DevCtx->AopInterrupt != NULL) {
                    WdfInterruptAcquireLock(DevCtx->AopInterrupt);
                }
                if (apple_admac_configure_aop_rx(&DevCtx->AdmacAop,
                                                 newAdmacCh,
                                                 (uint64_t)sCtx->DmaPa.QuadPart,
                                                 sCtx->DmaBufferBytes,
                                                 sCtx->PeriodBytes) == APPLE_AUD_OK) {
                    (void)apple_admac_start(&DevCtx->AdmacAop, ADMAC_DIR_RX, newAdmacCh);
                }
                if (DevCtx->AopInterrupt != NULL) {
                    WdfInterruptReleaseLock(DevCtx->AopInterrupt);
                }
            }
        } else if (!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) {
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            if (apple_admac_configure_cyclic(&DevCtx->Admac,
                                             ADMAC_DIR_RX,
                                             newAdmacCh,
                                             (uint64_t)sCtx->DmaPa.QuadPart,
                                             sCtx->DmaBufferBytes,
                                             sCtx->PeriodBytes,
                                             32U,
                                             newDmaCh) == APPLE_AUD_OK &&
                wasRunning) {
                (void)apple_admac_start(&DevCtx->Admac, ADMAC_DIR_RX, newAdmacCh);
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
        }
    }
    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

    if (DevCtx->MicJack != NULL) {
        AcxJackChangeStateNotification(DevCtx->MicJack);
    }
}

/* ==========================================================================
 * Pure-Integer Host PCM <-> Q31 Sample Pack/Unpack Helpers (0 FPU)
 * ========================================================================== */

static __forceinline int32_t AppleAudio_ReadHostSampleAsQ31(_In_ const UCHAR *Base,
                                                            _In_ ULONG SampleIndex,
                                                            _In_ ULONG BitsPerSample,
                                                            _In_ BOOLEAN IsFloat32) {
    return apple_audio_read_host_sample_q31(
        (const uint8_t *)Base, SampleIndex, BitsPerSample, IsFloat32 ? true : false);
}

static __forceinline int32_t AppleAudio_ApplyGainQ30(_In_ int32_t SampleQ31,
                                                     _In_ int32_t GainQ30,
                                                     _In_ BOOLEAN Muted) {
    if (Muted || GainQ30 <= 0) {
        return 0;
    }
    int64_t prod = (int64_t)SampleQ31 * (int64_t)GainQ30;
    int64_t scaled = (prod >= 0) ? (int64_t)((uint64_t)prod >> 30)
                                 : -(int64_t)((uint64_t)(-prod) >> 30);
    if (scaled > (int64_t)APPLE_DSP_Q31_MAX) {
        return APPLE_DSP_Q31_MAX;
    }
    if (scaled < -(int64_t)APPLE_DSP_Q31_MAX) {
        return -APPLE_DSP_Q31_MAX;
    }
    return (int32_t)scaled;
}

/* Pure-integer DISPATCH_LEVEL-safe capture packet materializer (0 FPU):
 * Converts a completed capture packet from cyclic ADMAC DMA ring (`DmaVa`) into the
 * shared WaveRT host packet ring (`HostRingVa`) BEFORE AcxRtStreamNotifyPacketComplete()
 * so Windows 11 shared-mode AudioDG (which reads HostRingVa directly without calling
 * EvtAcxStreamGetCapturePacket) always observes live beamformed microphone audio!
 * Serialized by leaf spinlock DevCtx->CaptureDspLock so concurrent DPC, GetCapturePacket,
 * and ReleaseStreamBuffers can never race or double-process the same packet. */
static BOOLEAN AppleAudio_MaterializeCapturePacket(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                                   _In_ PAPPLE_STREAM_CONTEXT StreamCtx,
                                                   _In_ ULONGLONG PacketIndex,
                                                   _In_ ULONGLONG StartQpc) {
    if (DevCtx == NULL || StreamCtx == NULL || StreamCtx->IsRender) {
        return FALSE;
    }

    KIRQL capIrql;
    KeAcquireSpinLock(&DevCtx->CaptureDspLock, &capIrql);

    if (!StreamCtx->Running ||
        StreamCtx->HostRingVa == NULL || StreamCtx->DmaVa == NULL ||
        StreamCtx->PacketCount == 0U || StreamCtx->HostBlockAlign == 0U ||
        StreamCtx->HostPacketBytes == 0U ||
        StreamCtx->DmaBufferBytes == 0U || StreamCtx->PacketDmaBytes == 0U) {
        KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);
        return FALSE;
    }

    ULONG hostSlot = (ULONG)(PacketIndex % (ULONGLONG)StreamCtx->PacketCount);
    if (StartQpc != 0ULL && hostSlot < 64U) {
        StreamCtx->CapturePacketStartQpc[hostSlot]    = StartQpc;
        StreamCtx->HasCapturePacketStartQpc[hostSlot] = TRUE;
    }

    if (StreamCtx->HasMaterializedCapture &&
        PacketIndex <= StreamCtx->LastMaterializedCapturePacket) {
        /* Already converted by DPC (or earlier GetCapturePacket) — skip redundant work */
        KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);
        return TRUE;
    }

    ULONGLONG relPkt = (PacketIndex >= StreamCtx->RunStartPacket)
                           ? (PacketIndex - StreamCtx->RunStartPacket)
                           : 0ULL;
    ULONG dmaByteOff = (ULONG)((relPkt * (ULONGLONG)StreamCtx->PacketDmaBytes) %
                               (ULONGLONG)StreamCtx->DmaBufferBytes);
    ULONG numFrames = StreamCtx->HostPacketBytes / StreamCtx->HostBlockAlign;
    uint8_t *dstPacket =
        (uint8_t *)StreamCtx->HostRingVa + ((SIZE_T)hostSlot * (SIZE_T)StreamCtx->HostPacketBytes);

    /* Ensure all non-coherent ADMAC RX writes to DRAM are globally visible before reading */
    AppleAudio_DmaFullBarrier();

    int32_t pktPeak = 0;
    apple_aud_status_t st = apple_audio_materialize_capture_packet(
        &DevCtx->AopBeamformer,
        &DevCtx->CaptureVolMute,
        (const volatile uint32_t *)StreamCtx->DmaVa,
        StreamCtx->DmaBufferBytes,
        dmaByteOff,
        dstPacket,
        numFrames,
        StreamCtx->HostChannels,
        StreamCtx->BitsPerSample,
        StreamCtx->IsFloat32 ? true : false,
        StreamCtx->UseAopAdmac ? true : false,
        &pktPeak);

    if (st == APPLE_AUD_OK) {
        StreamCtx->LastMaterializedCapturePacket = PacketIndex;
        StreamCtx->HasMaterializedCapture        = TRUE;
    }

    KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);

    if (st == APPLE_AUD_OK) {
        (void)InterlockedIncrement(&DevCtx->TotalCapturePacketsMaterialized);
        if (pktPeak > 0) {
            LONG prevPeak = InterlockedCompareExchange(&DevCtx->LastCapturePeakPcm16, 0, 0);
            while ((LONG)pktPeak > prevPeak) {
                LONG old = InterlockedCompareExchange(
                    &DevCtx->LastCapturePeakPcm16, (LONG)pktPeak, prevPeak);
                if (old == prevPeak) {
                    break;
                }
                prevPeak = old;
            }
        }
        return TRUE;
    }
    return FALSE;
}

/* ==========================================================================
 * ACX RT Stream Callbacks
 * ========================================================================== */

static VOID AppleAudio_ReleaseStreamBuffers(_In_ PAPPLE_STREAM_CONTEXT StreamCtx) {
    if (StreamCtx == NULL) {
        return;
    }

    PMDL                hostMdl        = NULL;
    PVOID               hostVa         = NULL;
    WDFCOMMONBUFFER     dmaCommon      = NULL;
    PVOID               dmaRawAlloc    = NULL;
    SIZE_T              dmaRawSize     = 0U;
    MEMORY_CACHING_TYPE dmaCacheType   = MmNonCached;

    /* Detach ring pointers under HardwareLock (-> CaptureDspLock for capture) before freeing
     * so a concurrent DPC zeroing render periods or materializing capture packets can never
     * touch freed HostRingVa or DmaVa! */
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx =
        (StreamCtx->Device != NULL) ? AppleAudioGetDeviceContext(StreamCtx->Device) : NULL;
    KIRQL hwIrql = PASSIVE_LEVEL;
    KIRQL capIrql = PASSIVE_LEVEL;
    BOOLEAN hwLocked = (devCtx != NULL) ? TRUE : FALSE;
    BOOLEAN capLocked = (!StreamCtx->IsRender && devCtx != NULL) ? TRUE : FALSE;
    if (hwLocked) {
        KeAcquireSpinLock(&devCtx->HardwareLock, &hwIrql);
    }
    if (capLocked) {
        KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
    }

    hostMdl       = StreamCtx->HostRingMdl;
    hostVa        = StreamCtx->HostRingVa;
    dmaCommon     = StreamCtx->DmaCommonBuffer;
    dmaRawAlloc   = StreamCtx->DmaRawAlloc;
    dmaRawSize    = StreamCtx->DmaRawSize;
    dmaCacheType  = StreamCtx->DmaCacheType;

    StreamCtx->HostRingMdl                   = NULL;
    StreamCtx->HostRingMdlBytes              = 0U;
    StreamCtx->HostRingVa                    = NULL;
    StreamCtx->DmaCommonBuffer               = NULL;
    StreamCtx->DmaRawAlloc                   = NULL;
    StreamCtx->DmaRawSize                    = 0U;
    StreamCtx->DmaCacheType                  = MmNonCached;
    StreamCtx->DmaVa                         = NULL;
    StreamCtx->DmaPa.QuadPart                = 0;
    StreamCtx->DmaBufferBytes                = 0U;
    StreamCtx->PeriodBytes                   = 0U;
    StreamCtx->DmaPeriodCount                = 0U;
    StreamCtx->PacketDmaBytes                = 0U;
    StreamCtx->ExactPeriodMatch              = FALSE;
    StreamCtx->HostPacketBytes               = 0U;
    StreamCtx->PacketCount                   = 0U;
    StreamCtx->LastMaterializedCapturePacket = 0ULL;
    StreamCtx->HasMaterializedCapture        = FALSE;
    StreamCtx->LastNotifiedQpc               = 0ULL;
    RtlZeroMemory(StreamCtx->HasCapturePacketStartQpc, sizeof(StreamCtx->HasCapturePacketStartQpc));

    if (capLocked) {
        KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
    }
    if (hwLocked) {
        KeReleaseSpinLock(&devCtx->HardwareLock, hwIrql);
    }

    if (hostMdl != NULL) {
        if (hostVa != NULL) {
            MmUnmapLockedPages(hostVa, hostMdl);
        }
        MmFreePagesFromMdl(hostMdl);
        ExFreePool(hostMdl);
    } else if (hostVa != NULL) {
        ExFreePoolWithTag(hostVa, APPLE_AUDIO_POOL_TAG);
    }
    if (dmaCommon != NULL) {
        WdfObjectDelete(dmaCommon);
    }
    if (dmaRawAlloc != NULL) {
        AppleAudio_FreeUncachedDmaBuffer(dmaRawAlloc, dmaRawSize, dmaCacheType);
    }
}

static VOID AppleAudio_EvtStreamCleanup(_In_ WDFOBJECT StreamObject) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext((ACXSTREAM)StreamObject);
    AppleAudio_ReleaseStreamBuffers(streamCtx);
}

/* Compute exact monotonic bytes transferred by ADMAC for this stream across
 * RUN/PAUSE cycles using mainline double-read REPORT_RING/RESIDUE protocol.
 * Caller MUST hold DevCtx->HardwareLock! */
static ULONGLONG AppleAudio_QueryStreamTotalBytesLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                                        _In_ PAPPLE_STREAM_CONTEXT StreamCtx) {
    ULONGLONG totalBytes = StreamCtx->RunStartBytes;
    if (!StreamCtx->Running || StreamCtx->AdmacChannel >= ADMAC_MAX_CHANNELS) {
        if (totalBytes < StreamCtx->LastReportedTotalBytes) {
            totalBytes = StreamCtx->LastReportedTotalBytes;
        }
        return totalBytes;
    }

    uint64_t liveTotal = 0ULL;
    if (StreamCtx->IsHdmi) {
        return totalBytes;
    }
    if (StreamCtx->UseIopAudio && DevCtx->IopAudioReady && DevCtx->IopAudio.initialized) {
        uint64_t iopFrames = 0ULL;
        if (apple_audio_iop_get_position(&DevCtx->IopAudio,
                                         StreamCtx->IopStreamId,
                                         false,
                                         &iopFrames,
                                         NULL,
                                         NULL) == APPLE_AUD_OK) {
            ULONG dmaFrameBytes = (StreamCtx->DmaChannels > 0U)
                                      ? (StreamCtx->DmaChannels * (ULONG)sizeof(int32_t))
                                      : (2U * (ULONG)sizeof(int32_t));
            ULONGLONG iopDelta = (iopFrames >= StreamCtx->IopFramesAtRunStart)
                                     ? ((iopFrames - StreamCtx->IopFramesAtRunStart) * (ULONGLONG)dmaFrameBytes)
                                     : 0ULL;
            if (StreamCtx->RunStartBytes + iopDelta > totalBytes) {
                totalBytes = StreamCtx->RunStartBytes + iopDelta;
            }
        }
    }
    if (!StreamCtx->IsRender && StreamCtx->UseAopAdmac) {
        if (DevCtx->AopAdmacReady && DevCtx->AopMicPowered) {
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            const apple_admac_chan_t *chan = &DevCtx->AdmacAop.rx[StreamCtx->AdmacChannel];
            if (chan->running &&
                apple_admac_get_total_bytes_live(&DevCtx->AdmacAop, ADMAC_DIR_RX,
                                                 StreamCtx->AdmacChannel, &liveTotal) == APPLE_AUD_OK) {
                ULONGLONG admacDelta = (liveTotal >= StreamCtx->AdmacBytesAtRunStart)
                                           ? (liveTotal - StreamCtx->AdmacBytesAtRunStart)
                                           : 0ULL;
                totalBytes = StreamCtx->RunStartBytes + admacDelta;
            }
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
        }
    } else if (!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) {
        apple_admac_dir_t dir = StreamCtx->IsRender ? ADMAC_DIR_TX : ADMAC_DIR_RX;
        if (DevCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
        }
        const apple_admac_chan_t *chan =
            (dir == ADMAC_DIR_TX) ? &DevCtx->Admac.tx[StreamCtx->AdmacChannel]
                                  : &DevCtx->Admac.rx[StreamCtx->AdmacChannel];
        if (chan->running &&
            apple_admac_get_total_bytes_live(&DevCtx->Admac, dir,
                                             StreamCtx->AdmacChannel, &liveTotal) == APPLE_AUD_OK) {
            ULONGLONG admacDelta = (liveTotal >= StreamCtx->AdmacBytesAtRunStart)
                                       ? (liveTotal - StreamCtx->AdmacBytesAtRunStart)
                                       : 0ULL;
            totalBytes = StreamCtx->RunStartBytes + admacDelta;
        }
        if (DevCtx->AdmacInterrupt != NULL) {
            WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
        }
    }

    /* Guarantee strict monotonicity so GetPresentationPosition / GetCurrentPacket
     * can NEVER jump backwards by a period across descriptor wraps! */
    if (totalBytes < StreamCtx->LastReportedTotalBytes) {
        totalBytes = StreamCtx->LastReportedTotalBytes;
    } else {
        StreamCtx->LastReportedTotalBytes = totalBytes;
    }
    return totalBytes;
}

static NTSTATUS AppleAudio_EvtStreamPrepareHardware(_In_ ACXSTREAM Stream) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);

    if (streamCtx->DmaPa.QuadPart == 0 ||
        streamCtx->DmaVa == NULL ||
        streamCtx->DmaBufferBytes == 0U ||
        streamCtx->PeriodBytes == 0U ||
        streamCtx->PacketDmaBytes == 0U) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (streamCtx->IsRender && streamCtx->IsHdmi) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        streamCtx->CurrentPacketIndex        = 0ULL;
        streamCtx->CompletedPacketCount      = 0ULL;
        streamCtx->NextCaptureReadPacket     = 0ULL;
        streamCtx->RunStartPacket            = 0ULL;
        streamCtx->RunStartBytes             = 0ULL;
        streamCtx->AdmacBytesAtRunStart      = 0ULL;
        streamCtx->LastReportedTotalBytes    = 0ULL;
        streamCtx->LastSubmittedRenderPacket = 0ULL;
        streamCtx->HasSubmittedRenderPacket  = FALSE;
        streamCtx->FramesPresented           = 0ULL;
        streamCtx->UseIopAudio               = FALSE;
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
        return STATUS_SUCCESS;
    }

    if (devCtx->iop_audio_mode && !devCtx->El2AopAudioMode &&
        (!devCtx->IopAudioReady || !devCtx->IopAudio.initialized)) {
        /* Fail closed when M4 iop-audio-controller MMIO/RTKit & EL2 AOPAudioService are absent */
        return STATUS_DEVICE_NOT_READY;
    }

    /* Reset monotonic stream progress & zero cyclic DMA buffer cleanly */
    AppleAudio_ZeroUncachedDma(streamCtx->DmaVa, streamCtx->DmaBufferBytes);

    /* Arm Q31 Speaker Protection DSP with live volume/mute + smooth fade-in BEFORE
     * Windows AudioDG pre-rolls initial packets (0, 1) during PAUSE state.
     * Hardware safety invariant: SN012776/TAS5770L amps stay strictly hardware-muted until
     * EvtStreamRun starts MCA/IOP clocks + ADMAC TX! */
    if (streamCtx->IsRender && !streamCtx->IsHeadphone && devCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        bool dspMuted = (!devCtx->SpeakerAmpsReady ||
                         AppleAudio_SpeakerIsEmergencyMuted(devCtx) ||
                         apple_speaker_dsp_get_trip_flags(&devCtx->SpeakerDsp) != SPEAKER_TRIP_NONE ||
                         apple_audio_vol_is_all_muted(&devCtx->SpeakerVolMute));
        int32_t gainQ30 = apple_audio_vol_effective_gain_q30(&devCtx->SpeakerVolMute);
        (void)apple_speaker_dsp_set_master_gain(&devCtx->SpeakerDsp, gainQ30);
        (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, dspMuted);
        (void)apple_speaker_dsp_start_fade_in(&devCtx->SpeakerDsp);
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    }

    apple_aud_status_t st = APPLE_AUD_OK;
    if (devCtx->iop_audio_mode && !devCtx->El2AopAudioMode) {
        uint32_t iopSid = streamCtx->IsRender
                              ? (streamCtx->IsHeadphone ? APPLE_IOP_STREAM_HP_TX : APPLE_IOP_STREAM_SPK_TX)
                              : (streamCtx->UseAopAdmac ? APPLE_IOP_STREAM_DMIC_RX : APPLE_IOP_STREAM_HS_RX);
        apple_iop_dir_t iopDir = streamCtx->IsRender ? APPLE_IOP_DIR_TX : APPLE_IOP_DIR_RX;
        uint32_t dmaCh = (streamCtx->DmaChannels > 0U) ? streamCtx->DmaChannels : 2U;
        uint32_t slotMask = (dmaCh >= 32U) ? 0xFFFFFFFFU : ((1U << dmaCh) - 1U);
        if (devCtx->IopAudio.streams[iopSid].state == APPLE_IOP_STREAM_CLOSED) {
            st = apple_audio_iop_open_stream(&devCtx->IopAudio, iopSid, iopDir);
        }
        if (st == APPLE_AUD_OK) {
            st = apple_audio_iop_set_format(
                &devCtx->IopAudio, iopSid, streamCtx->SampleRateHz, 32U, dmaCh, slotMask);
        }
        if (st == APPLE_AUD_OK) {
            st = apple_audio_iop_register_dma(
                &devCtx->IopAudio,
                iopSid,
                (uint64_t)streamCtx->DmaPa.QuadPart,
                streamCtx->DmaBufferBytes,
                streamCtx->PeriodBytes);
        }
        if (st != APPLE_AUD_OK) {
            return STATUS_UNSUCCESSFUL;
        }
        streamCtx->UseIopAudio         = TRUE;
        streamCtx->IopStreamId         = iopSid;
        streamCtx->IopFramesAtRunStart = 0ULL;
    } else {
        streamCtx->UseIopAudio = FALSE;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    streamCtx->CurrentPacketIndex            = 0ULL;
    streamCtx->CompletedPacketCount          = 0ULL;
    streamCtx->NextCaptureReadPacket         = 0ULL;
    streamCtx->LastMaterializedCapturePacket = 0ULL;
    streamCtx->HasMaterializedCapture        = FALSE;
    streamCtx->RunStartPacket                = 0ULL;
    streamCtx->RunStartBytes             = 0ULL;
    streamCtx->AdmacBytesAtRunStart      = 0ULL;
    streamCtx->LastReportedTotalBytes    = 0ULL;
    streamCtx->LastSubmittedRenderPacket = 0ULL;
    streamCtx->HasSubmittedRenderPacket  = FALSE;
    streamCtx->LastNotifiedQpc           = 0ULL;
    RtlZeroMemory(streamCtx->HasCapturePacketStartQpc, sizeof(streamCtx->HasCapturePacketStartQpc));
    streamCtx->FramesPresented           = 0ULL;

    if ((!streamCtx->IsRender && streamCtx->UseAopAdmac && devCtx->AopAdmacReady) ||
        devCtx->El2AopAudioMode) {
        /* Defer ADMAC register programming to EvtStreamRun AFTER EL2 AOPAudioService powers on
         * the stream ('spkr'/'cout'/'cin '/'hpai') so we NEVER touch a clock-gated ADMAC. */
        if (streamCtx->IsRender && streamCtx->IsHeadphone) {
            devCtx->ActiveHeadphoneStream = streamCtx;
        } else if (streamCtx->IsRender) {
            devCtx->ActiveRenderStream = streamCtx;
        } else {
            devCtx->ActiveCaptureStream = streamCtx;
        }
    } else {
        apple_admac_dir_t dir = streamCtx->IsRender ? ADMAC_DIR_TX : ADMAC_DIR_RX;
        uint32_t frameWords = (streamCtx->DmaChannels > 0U) ? streamCtx->DmaChannels : 2U;
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
        }
        st = apple_admac_configure_cyclic(
            &devCtx->Admac,
            dir,
            streamCtx->AdmacChannel,
            (uint64_t)streamCtx->DmaPa.QuadPart,
            streamCtx->DmaBufferBytes,
            streamCtx->PeriodBytes,
            32U,
            frameWords);
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
        }
        if (st == APPLE_AUD_OK) {
            if (streamCtx->IsRender && streamCtx->IsHeadphone) {
                devCtx->ActiveHeadphoneStream = streamCtx;
            } else if (streamCtx->IsRender) {
                devCtx->ActiveRenderStream = streamCtx;
            } else {
                devCtx->ActiveCaptureStream = streamCtx;
            }
        }
    }
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
    return (st == APPLE_AUD_OK) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

static NTSTATUS AppleAudio_EvtStreamReleaseHardware(_In_ ACXSTREAM Stream) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);
    if (streamCtx->IsRender && streamCtx->IsHdmi) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        streamCtx->Running                  = FALSE;
        streamCtx->CurrentPacketIndex       = 0ULL;
        streamCtx->CompletedPacketCount     = 0ULL;
        streamCtx->NextCaptureReadPacket    = 0ULL;
        streamCtx->RunStartPacket           = 0ULL;
        streamCtx->RunStartBytes            = 0ULL;
        streamCtx->AdmacBytesAtRunStart     = 0ULL;
        streamCtx->LastReportedTotalBytes   = 0ULL;
        streamCtx->HasSubmittedRenderPacket = FALSE;
        streamCtx->FramesPresented          = 0ULL;
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
        return STATUS_SUCCESS;
    }
    BOOLEAN wasAop = (!streamCtx->IsRender && streamCtx->UseAopAdmac);
    BOOLEAN wasIop = streamCtx->UseIopAudio;
    ULONG   iopSid = streamCtx->IopStreamId;

    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    if (wasAop) {
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AopInterrupt);
        }
        if (devCtx->AopMicPowered && devCtx->AdmacAop.mmio.read32 != NULL) {
            (void)apple_admac_stop(&devCtx->AdmacAop, ADMAC_DIR_RX, streamCtx->AdmacChannel);
            if (streamCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
                devCtx->AdmacAop.rx[streamCtx->AdmacChannel].configured = false;
            }
        } else {
            AppleAudio_ClearAdmacChanSwStateLocked(&devCtx->AdmacAop, ADMAC_DIR_RX, streamCtx->AdmacChannel);
        }
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AopInterrupt);
        }
    } else if (!wasIop || (devCtx->Admac.mmio.read32 != NULL)) {
        apple_admac_dir_t dir = streamCtx->IsRender ? ADMAC_DIR_TX : ADMAC_DIR_RX;
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
        }
        if ((!devCtx->El2AopAudioMode || devCtx->AopBasePowered) &&
            devCtx->Admac.mmio.read32 != NULL) {
            (void)apple_admac_stop(&devCtx->Admac, dir, streamCtx->AdmacChannel);
            if (streamCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
                if (dir == ADMAC_DIR_TX) {
                    devCtx->Admac.tx[streamCtx->AdmacChannel].configured = false;
                } else {
                    devCtx->Admac.rx[streamCtx->AdmacChannel].configured = false;
                }
            }
        } else {
            /* Even when EL2 already clock-gated admac-base-ns (AopBasePowered == FALSE),
             * ALWAYS clear software channel state so subsequent configure_cyclic never hits
             * APPLE_AUD_ERR_BUSY! */
            AppleAudio_ClearAdmacChanSwStateLocked(&devCtx->Admac, dir, streamCtx->AdmacChannel);
        }
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
        }
    }

    if (streamCtx->IsRender && streamCtx->IsHeadphone &&
        devCtx->ActiveHeadphoneStream == streamCtx) {
        devCtx->ActiveHeadphoneStream = NULL;
    } else if (streamCtx->IsRender && !streamCtx->IsHeadphone &&
               devCtx->ActiveRenderStream == streamCtx) {
        devCtx->ActiveRenderStream = NULL;
    } else if (!streamCtx->IsRender && devCtx->ActiveCaptureStream == streamCtx) {
        devCtx->ActiveCaptureStream = NULL;
    }
    streamCtx->Running                       = FALSE;
    streamCtx->CurrentPacketIndex            = 0ULL;
    streamCtx->CompletedPacketCount          = 0ULL;
    streamCtx->NextCaptureReadPacket         = 0ULL;
    streamCtx->LastMaterializedCapturePacket = 0ULL;
    streamCtx->HasMaterializedCapture        = FALSE;
    streamCtx->RunStartPacket                = 0ULL;
    streamCtx->RunStartBytes            = 0ULL;
    streamCtx->AdmacBytesAtRunStart     = 0ULL;
    streamCtx->LastReportedTotalBytes   = 0ULL;
    streamCtx->HasSubmittedRenderPacket = FALSE;
    streamCtx->LastNotifiedQpc          = 0ULL;
    RtlZeroMemory(streamCtx->HasCapturePacketStartQpc, sizeof(streamCtx->HasCapturePacketStartQpc));
    streamCtx->FramesPresented          = 0ULL;
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    if (streamCtx->IsRender && !streamCtx->IsHeadphone) {
        if (devCtx->SpeakerDspReady) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
        }
        if (devCtx->SpeakerAmpsReady) {
            (void)AppleAudio_SpeakerSoftMuteAll(devCtx);
        }
        (void)apple_mca_stop_tx(&devCtx->Mca, MCA_CLUSTER_SPEAKER);
        if (devCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, FALSE);
        }
    } else if (streamCtx->IsRender && streamCtx->IsHeadphone) {
        if (devCtx->HeadphoneCodecReady) {
            (void)apple_cs42l84_stop_playback(&devCtx->HeadphoneCodec);
        }
        (void)apple_mca_stop_tx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
        if (devCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_COUT, FALSE);
        }
    } else if (wasAop && devCtx->AopMicPowered) {
        (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
    } else if (!streamCtx->IsRender) {
        if (devCtx->HeadphoneCodecReady &&
            (devCtx->HeadphoneCodec.stream_use & CS42L84_STREAM_CAPTURE) != 0U) {
            (void)apple_cs42l84_stop_capture(&devCtx->HeadphoneCodec);
        }
        (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
        (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_DMIC);
        if (devCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_CIN, FALSE);
        }
    }
    if (wasIop && devCtx->IopAudioReady && devCtx->IopAudio.initialized) {
        (void)apple_audio_iop_close_stream(&devCtx->IopAudio, iopSid);
    }
    streamCtx->UseIopAudio = FALSE;
    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamRun(_In_ ACXSTREAM Stream) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);
    if (streamCtx->IsRender && streamCtx->IsHdmi) {
        if (devCtx->HdmiAudio.connected) {
            (void)apple_hdmi_audio_build_infoframe(
                &devCtx->HdmiAudio,
                streamCtx->SampleRateHz,
                streamCtx->HostChannels,
                streamCtx->BitsPerSample);
        }
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        streamCtx->Running = TRUE;
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
        return STATUS_SUCCESS;
    }
    if (devCtx->iop_audio_mode && !devCtx->El2AopAudioMode &&
        (!devCtx->IopAudioReady || !devCtx->IopAudio.initialized)) {
        return STATUS_DEVICE_NOT_READY;
    }

    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);

    BOOLEAN useAop = (!streamCtx->IsRender && streamCtx->UseAopAdmac && devCtx->AopAdmacReady);
    if (!streamCtx->IsRender && devCtx->El2AopAudioMode && !useAop && !AppleAudio_El2CinReady(devCtx)) {
        /* Guardrail: only allow M4 EL2 headset mic RX when EL2 reports 'cin ' ready */
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    ULONG el2BaseBit = 0U;
    if (devCtx->El2AopAudioMode && !useAop) {
        el2BaseBit = (streamCtx->IsRender && streamCtx->IsHeadphone)
                         ? APPLE_EL2_AOP_AUD_BIT_COUT
                         : (streamCtx->IsRender ? APPLE_EL2_AOP_AUD_BIT_SPKR
                                                : APPLE_EL2_AOP_AUD_BIT_CIN);
        if (!AppleAudio_SetEl2AopAudioStream(devCtx, el2BaseBit, TRUE)) {
            KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
            return STATUS_DEVICE_NOT_READY;
        }
    }

    /* Step 1: Prepare MCA clocks + port muxes + SERDES SYNC_SEL reset AND bring up
     * I2C codecs/amps BEFORE starting ADMAC! */
    if (streamCtx->IsRender && streamCtx->IsHeadphone) {
        if (apple_mca_prepare_tx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE) != APPLE_AUD_OK) {
            if (el2BaseBit != 0U) {
                (void)AppleAudio_SetEl2AopAudioStream(devCtx, el2BaseBit, FALSE);
            }
            KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
            return STATUS_DEVICE_NOT_READY;
        }
        if (devCtx->HeadphoneCodecReady) {
            devCtx->HeadphoneCodec.target_vol = AppleAudio_ReadHeadphoneVolCodeLocked(
                devCtx, devCtx->HeadphoneCodec.uses_16bit_regs ? TRUE : FALSE);
            uint32_t hpBclk = devCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz;
            (void)apple_cs42l84_start_playback(
                &devCtx->HeadphoneCodec, streamCtx->SampleRateHz, hpBclk);
            InterlockedExchange(&devCtx->Cs42DiagDirty, 1);
        }
    } else if (streamCtx->IsRender) {
        BOOLEAN spkCanUnmute = FALSE;
        if (devCtx->SpeakerDspReady) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            int32_t gainQ30 = apple_audio_vol_effective_gain_q30(&devCtx->SpeakerVolMute);
            bool spkMuted = (!devCtx->SpeakerAmpsReady ||
                             AppleAudio_SpeakerIsEmergencyMuted(devCtx) ||
                             apple_speaker_dsp_get_trip_flags(&devCtx->SpeakerDsp) != SPEAKER_TRIP_NONE ||
                             apple_audio_vol_is_all_muted(&devCtx->SpeakerVolMute));
            (void)apple_speaker_dsp_set_master_gain(&devCtx->SpeakerDsp, gainQ30);
            (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, spkMuted);
            /* Only reset fade-in ramp when no pre-rolled packet already faded in from 0 */
            if (!streamCtx->HasSubmittedRenderPacket) {
                (void)apple_speaker_dsp_start_fade_in(&devCtx->SpeakerDsp);
            }
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            spkCanUnmute = (!spkMuted) ? TRUE : FALSE;
        }
        if (apple_mca_prepare_tx(&devCtx->Mca, MCA_CLUSTER_SPEAKER) != APPLE_AUD_OK) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            if (el2BaseBit != 0U) {
                (void)AppleAudio_SetEl2AopAudioStream(devCtx, el2BaseBit, FALSE);
            }
            KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
            return STATUS_DEVICE_NOT_READY;
        }
        if (spkCanUnmute) {
            if (AppleAudio_SpeakerSoftStart(devCtx, SN012776_DVC_DEFAULT_SAFE) != APPLE_AUD_OK) {
                KIRQL dspIrql;
                KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
                (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
                KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            }
        }
    } else if (useAop) {
        {
            KIRQL capIrql;
            KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
            apple_aop_beamformer_reset(&devCtx->AopBeamformer);
            streamCtx->LastMaterializedCapturePacket = 0ULL;
            streamCtx->HasMaterializedCapture        = FALSE;
            RtlZeroMemory(streamCtx->HasCapturePacketStartQpc, sizeof(streamCtx->HasCapturePacketStartQpc));
            KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
        }
        InterlockedExchange(&devCtx->LastCapturePeakPcm16, 0);
        BOOLEAN micReady = AppleAudio_SetEl2AopMicPower(devCtx, TRUE);
        if (!micReady && devCtx->El2CtrlValid && devCtx->El2CtrlVa != NULL) {
            ULONG pollOff = devCtx->El2AopAudioMode
                                ? APPLE_EL2_AOP_AUDIO_CTRL_OFF
                                : APPLE_EL2_AOP_MIC_CTRL_OFF;
            ULONG pollBit = devCtx->El2AopAudioMode
                                ? (APPLE_EL2_AOP_AUD_BIT_HPAI << 8)
                                : (1U << 2);
            for (ULONG poll = 0U; poll < 10U; ++poll) {
                ULONG ctrl = READ_REGISTER_ULONG(
                    (PULONG)((PUCHAR)devCtx->El2CtrlVa + pollOff));
                if ((ctrl & pollBit) != 0U) {
                    if (devCtx->AopInterrupt != NULL) {
                        WdfInterruptAcquireLock(devCtx->AopInterrupt);
                        devCtx->AopMicPowered = TRUE;
                        WdfInterruptReleaseLock(devCtx->AopInterrupt);
                    } else {
                        devCtx->AopMicPowered = TRUE;
                    }
                    micReady = TRUE;
                    break;
                }
                AppleAudio_DelayUs(devCtx, 5000U);
            }
        }
        if (!micReady) {
            KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
            return STATUS_DEVICE_NOT_READY;
        }
        if (devCtx->iop_audio_mode && !devCtx->El2AopAudioMode) {
            if (apple_mca_start_rx(&devCtx->Mca, MCA_CLUSTER_DMIC) != APPLE_AUD_OK) {
                (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
                KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
                return STATUS_DEVICE_NOT_READY;
            }
        }
    } else {
        {
            KIRQL capIrql;
            KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
            streamCtx->LastMaterializedCapturePacket = 0ULL;
            streamCtx->HasMaterializedCapture        = FALSE;
            RtlZeroMemory(streamCtx->HasCapturePacketStartQpc, sizeof(streamCtx->HasCapturePacketStartQpc));
            KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
        }
        InterlockedExchange(&devCtx->LastCapturePeakPcm16, 0);
        uint32_t rxCluster = (devCtx->ActiveCaptureRoute == APPLE_AUD_CAP_HEADSET_MIC)
                                 ? MCA_CLUSTER_HEADPHONE
                                 : MCA_CLUSTER_DMIC;
        if (apple_mca_start_rx(&devCtx->Mca, rxCluster) != APPLE_AUD_OK) {
            if (el2BaseBit != 0U) {
                (void)AppleAudio_SetEl2AopAudioStream(devCtx, el2BaseBit, FALSE);
            }
            KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
            return STATUS_DEVICE_NOT_READY;
        }
        if (devCtx->ActiveCaptureRoute == APPLE_AUD_CAP_HEADSET_MIC &&
            devCtx->HeadphoneCodecReady) {
            uint32_t hpBclk = devCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz;
            (void)apple_cs42l84_start_capture(
                &devCtx->HeadphoneCodec, streamCtx->SampleRateHz, hpBclk);
        }
    }

    if (streamCtx->UseIopAudio && devCtx->IopAudioReady) {
        uint64_t f0 = 0ULL;
        (void)apple_audio_iop_get_position(&devCtx->IopAudio, streamCtx->IopStreamId, false, &f0, NULL, NULL);
        streamCtx->IopFramesAtRunStart = f0;
    }

    /* Step 2: Arm ADMAC cyclic DMA descriptors & start DMA engine (< 10 us!) */
    apple_aud_status_t st;
    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);

    if (useAop) {
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AopInterrupt);
        }
        st = apple_admac_configure_aop_rx(
            &devCtx->AdmacAop,
            streamCtx->AdmacChannel,
            (uint64_t)streamCtx->DmaPa.QuadPart,
            streamCtx->DmaBufferBytes,
            streamCtx->PeriodBytes);
        if (st == APPLE_AUD_OK) {
            streamCtx->AdmacBytesAtRunStart =
                devCtx->AdmacAop.rx[streamCtx->AdmacChannel].total_bytes_completed;
            streamCtx->LastReportedTotalBytes = streamCtx->RunStartBytes;
            st = apple_admac_start(&devCtx->AdmacAop, ADMAC_DIR_RX, streamCtx->AdmacChannel);
        }
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AopInterrupt);
        }
    } else if (streamCtx->UseIopAudio && (devCtx->Admac.mmio.read32 == NULL)) {
        /* M4 iop-audio-controller owns ADMA internally via RTKit shared ring */
        streamCtx->AdmacBytesAtRunStart   = 0ULL;
        streamCtx->LastReportedTotalBytes = streamCtx->RunStartBytes;
        st = APPLE_AUD_OK;
    } else {
        apple_admac_dir_t dir = streamCtx->IsRender ? ADMAC_DIR_TX : ADMAC_DIR_RX;
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
        }
        if (streamCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
            const apple_admac_chan_t *chan =
                (dir == ADMAC_DIR_TX) ? &devCtx->Admac.tx[streamCtx->AdmacChannel]
                                      : &devCtx->Admac.rx[streamCtx->AdmacChannel];
            if (!chan->configured || devCtx->El2AopAudioMode) {
                uint32_t frameWords = (streamCtx->DmaChannels > 0U) ? streamCtx->DmaChannels : 2U;
                st = apple_admac_configure_cyclic(
                    &devCtx->Admac,
                    dir,
                    streamCtx->AdmacChannel,
                    (uint64_t)streamCtx->DmaPa.QuadPart,
                    streamCtx->DmaBufferBytes,
                    streamCtx->PeriodBytes,
                    32U,
                    frameWords);
            } else {
                st = APPLE_AUD_OK;
            }
            if (st == APPLE_AUD_OK) {
                streamCtx->AdmacBytesAtRunStart = chan->total_bytes_completed;
                streamCtx->LastReportedTotalBytes = streamCtx->RunStartBytes;
                st = apple_admac_start(&devCtx->Admac, dir, streamCtx->AdmacChannel);
            }
        } else {
            st = APPLE_AUD_ERR_INVALID;
        }
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
        }
    }

    if (st == APPLE_AUD_OK) {
        if (!streamCtx->IsRender) {
            streamCtx->NextCaptureReadPacket = streamCtx->RunStartPacket;
        }
        streamCtx->Running = TRUE;
    }
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    if (st != APPLE_AUD_OK) {
        if (streamCtx->IsRender && streamCtx->IsHeadphone) {
            if (devCtx->HeadphoneCodecReady) {
                (void)apple_cs42l84_stop_playback(&devCtx->HeadphoneCodec);
            }
            (void)apple_mca_stop_tx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
        } else if (streamCtx->IsRender) {
            if (devCtx->SpeakerDspReady) {
                KIRQL dspIrql;
                KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
                (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
                KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            }
            if (devCtx->SpeakerAmpsReady) {
                (void)AppleAudio_SpeakerSoftMuteAll(devCtx);
            }
            (void)apple_mca_stop_tx(&devCtx->Mca, MCA_CLUSTER_SPEAKER);
        } else if (useAop) {
            (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
        } else {
            if (devCtx->HeadphoneCodecReady &&
                (devCtx->HeadphoneCodec.stream_use & CS42L84_STREAM_CAPTURE) != 0U) {
                (void)apple_cs42l84_stop_capture(&devCtx->HeadphoneCodec);
            }
            (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
            (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_DMIC);
        }
        if (el2BaseBit != 0U) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, el2BaseBit, FALSE);
        }
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
        return STATUS_UNSUCCESSFUL;
    }

    /* Step 3: Enable MCA TXA SERDES_STATUS_EN immediately after ADMAC TX is armed! */
    if (streamCtx->IsRender && streamCtx->IsHeadphone) {
        (void)apple_mca_enable_tx_serdes(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
    } else if (streamCtx->IsRender) {
        (void)apple_mca_enable_tx_serdes(&devCtx->Mca, MCA_CLUSTER_SPEAKER);
        /* Switch safety watchdog to active 200 ms (5 Hz) thermal/fault cadence */
        if (devCtx->SafetyWatchdogTimer != NULL &&
            InterlockedCompareExchange(&devCtx->WatchdogEnabled, 0, 0) != 0) {
            WdfTimerStart(devCtx->SafetyWatchdogTimer,
                          WDF_REL_TIMEOUT_IN_MS(APPLE_AUDIO_SAFETY_POLL_ACTIVE_MS));
        }
    }

    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamPause(_In_ ACXSTREAM Stream) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);
    if (streamCtx->IsRender && streamCtx->IsHdmi) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        streamCtx->Running                  = FALSE;
        streamCtx->HasSubmittedRenderPacket = FALSE;
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
        return STATUS_SUCCESS;
    }
    BOOLEAN useAop = (!streamCtx->IsRender && streamCtx->UseAopAdmac);

    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    ULONGLONG totalBytes = AppleAudio_QueryStreamTotalBytesLocked(devCtx, streamCtx);
    if (streamCtx->PacketDmaBytes > 0U) {
        ULONGLONG completedPkts = totalBytes / (ULONGLONG)streamCtx->PacketDmaBytes;
        if (completedPkts > streamCtx->CompletedPacketCount) {
            streamCtx->CompletedPacketCount = completedPkts;
        }
        streamCtx->RunStartPacket         = streamCtx->CompletedPacketCount;
        streamCtx->NextCaptureReadPacket  = streamCtx->CompletedPacketCount;
        streamCtx->RunStartBytes          = streamCtx->CompletedPacketCount * (ULONGLONG)streamCtx->PacketDmaBytes;
        streamCtx->LastReportedTotalBytes = streamCtx->RunStartBytes;
    } else {
        streamCtx->RunStartBytes          = totalBytes;
        streamCtx->LastReportedTotalBytes = totalBytes;
    }
    if (useAop) {
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AopInterrupt);
        }
        if (devCtx->AopMicPowered && devCtx->AdmacAop.mmio.read32 != NULL) {
            (void)apple_admac_stop(&devCtx->AdmacAop, ADMAC_DIR_RX, streamCtx->AdmacChannel);
            if (streamCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
                devCtx->AdmacAop.rx[streamCtx->AdmacChannel].configured = false;
            }
        } else {
            AppleAudio_ClearAdmacChanSwStateLocked(&devCtx->AdmacAop, ADMAC_DIR_RX, streamCtx->AdmacChannel);
        }
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AopInterrupt);
        }
    } else if (!streamCtx->UseIopAudio || (devCtx->Admac.mmio.read32 != NULL)) {
        apple_admac_dir_t dir = streamCtx->IsRender ? ADMAC_DIR_TX : ADMAC_DIR_RX;
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
        }
        if ((!devCtx->El2AopAudioMode || devCtx->AopBasePowered) &&
            devCtx->Admac.mmio.read32 != NULL) {
            (void)apple_admac_stop(&devCtx->Admac, dir, streamCtx->AdmacChannel);
            if (streamCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
                if (dir == ADMAC_DIR_TX) {
                    devCtx->Admac.tx[streamCtx->AdmacChannel].configured = false;
                } else {
                    devCtx->Admac.rx[streamCtx->AdmacChannel].configured = false;
                }
            }
        } else {
            /* Always clear software ADMAC state even when EL2 already gated admac-base-ns */
            AppleAudio_ClearAdmacChanSwStateLocked(&devCtx->Admac, dir, streamCtx->AdmacChannel);
        }
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
        }
    }
    streamCtx->Running                  = FALSE;
    streamCtx->HasSubmittedRenderPacket = FALSE;
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    if (streamCtx->DmaVa != NULL && streamCtx->DmaBufferBytes > 0U) {
        AppleAudio_ZeroUncachedDma(streamCtx->DmaVa, streamCtx->DmaBufferBytes);
    }

    if (streamCtx->IsRender && streamCtx->IsHeadphone) {
        /* Mute CS42L84 DAC & switch back to RCO BEFORE stopping MCA2 TX clocks */
        if (devCtx->HeadphoneCodecReady) {
            (void)apple_cs42l84_stop_playback(&devCtx->HeadphoneCodec);
        }
        (void)apple_mca_stop_tx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
        if (devCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_COUT, FALSE);
        }
    } else if (streamCtx->IsRender) {
        /* Soft-mute speaker amps BEFORE stopping MCA0 BCLK/LRCLK so TAS2764 never sees CLK_ERR */
        if (devCtx->SpeakerDspReady) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
        }
        if (devCtx->SpeakerAmpsReady) {
            (void)AppleAudio_SpeakerSoftMuteAll(devCtx);
        }
        (void)apple_mca_stop_tx(&devCtx->Mca, MCA_CLUSTER_SPEAKER);
        if (devCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, FALSE);
        }
    } else if (useAop) {
        /* Return AOP 'hpai' to 'idle' when built-in 3-mic capture stops */
        if (devCtx->iop_audio_mode && !devCtx->El2AopAudioMode) {
            (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_DMIC);
        }
        if (devCtx->AopMicPowered) {
            (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
        }
    } else {
        if (devCtx->HeadphoneCodecReady &&
            (devCtx->HeadphoneCodec.stream_use & CS42L84_STREAM_CAPTURE) != 0U) {
            (void)apple_cs42l84_stop_capture(&devCtx->HeadphoneCodec);
        }
        (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_HEADPHONE);
        (void)apple_mca_stop_rx(&devCtx->Mca, MCA_CLUSTER_DMIC);
        if (devCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_CIN, FALSE);
        }
    }

    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);

    /* Publish passive-level telemetry snapshot cleanly on pause (never in RT hot path) */
    AppleAudio_PublishDiagTelemetry(devCtx);

    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamGetHwLatency(_In_ ACXSTREAM Stream,
                                                 _Out_ ULONG *FifoSize,
                                                 _Out_ ULONG *Delay) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    if (FifoSize == NULL || Delay == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ULONG frameBytes = (streamCtx->HostBlockAlign > 0U) ? streamCtx->HostBlockAlign : 4U;
    /* 16-sample DSP lookahead window + ADMAC FIFO burst = 0.333 ms @ 48 kHz (3333 * 100 ns) */
    *FifoSize = APPLE_DSP_LOOKAHEAD_LEN * frameBytes;
    *Delay    = 3333U;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamAllocateRtPackets(_In_ ACXSTREAM Stream,
                                                      _In_ ULONG PacketCount,
                                                      _In_ ULONG PacketSize,
                                                      _Out_ PACX_RTPACKET *Packets) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);

    if (PacketCount == 0U || PacketCount > 64U || PacketSize == 0U ||
        Packets == NULL || devCtx->DmaEnabler == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Clean up any previously allocated buffers on this stream */
    AppleAudio_ReleaseStreamBuffers(streamCtx);

    ULONG activeDmaCh = (streamCtx->DmaChannels > 0U && streamCtx->DmaChannels <= APPLE_AUDIO_MAX_SPEAKERS)
                            ? streamCtx->DmaChannels
                            : (streamCtx->IsRender
                                   ? (streamCtx->IsHeadphone
                                          ? 2U
                                          : ((devCtx->Mca.speaker_channels > 2U) ? devCtx->Mca.speaker_channels : 2U))
                                   : (streamCtx->UseAopAdmac ? APPLE_AUDIO_MAX_DMIC_CH : 2U));
    ULONG altDmaCh = (!streamCtx->IsRender)
                         ? ((activeDmaCh == APPLE_AUDIO_MAX_DMIC_CH) ? 2U : APPLE_AUDIO_MAX_DMIC_CH)
                         : 0U;

    ULONG hostFrameBytes = streamCtx->HostBlockAlign;
    if (hostFrameBytes == 0U) {
        hostFrameBytes = streamCtx->HostChannels * (streamCtx->BitsPerSample / 8U);
    }
    if (hostFrameBytes == 0U) {
        return STATUS_INVALID_PARAMETER;
    }
    ULONG framesPerPacket = PacketSize / hostFrameBytes;
    if (framesPerPacket == 0U) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Compute EXACT ADMAC cyclic ring layout matching WaveRT packet boundaries
     * (strictly 16 KiB aligned buffer + 64B aligned exact packet period, ZERO 16 KiB
     * period-padding silence / clock drift!). */
    apple_audio_dma_layout_t dmaLayout;
    if (apple_audio_compute_dma_ring_layout(
            framesPerPacket,
            activeDmaCh,
            altDmaCh,
            PacketCount,
            4U * 1024U * 1024U,
            &dmaLayout) != APPLE_AUD_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Allocate page-aligned host RT packet ring backed by a real MDL via
     * MmAllocatePagesForMdlEx (REQUIRED by ACX 1.0/1.1: Acx01000.sys ONLY supports
     * WdfMemoryDescriptorTypeMdl for RtPacketBuffer, never WdfMemoryDescriptorTypeBuffer!). */
    ULONGLONG rawRingBytes64 = (ULONGLONG)PacketCount * (ULONGLONG)PacketSize;
    ULONGLONG mdlBytes64 = (rawRingBytes64 + ((ULONGLONG)PAGE_SIZE - 1ULL)) &
                           ~((ULONGLONG)PAGE_SIZE - 1ULL);
    if (rawRingBytes64 == 0ULL || mdlBytes64 == 0ULL ||
        mdlBytes64 > (16ULL * 1024ULL * 1024ULL)) {
        return STATUS_INVALID_PARAMETER;
    }
    SIZE_T mdlBytes = (SIZE_T)mdlBytes64;

    PHYSICAL_ADDRESS lowAddr, highAddr, skipBytes;
    lowAddr.QuadPart   = 0;
    highAddr.QuadPart  = 0x7FFFFFFFFFFFFFFFLL;
    skipBytes.QuadPart = 0;

    PMDL hostMdl = MmAllocatePagesForMdlEx(
        lowAddr,
        highAddr,
        skipBytes,
        mdlBytes,
        MmCached,
        MM_ALLOCATE_FULLY_REQUIRED);
    if (hostMdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (MmGetMdlByteCount(hostMdl) < mdlBytes) {
        MmFreePagesFromMdl(hostMdl);
        ExFreePool(hostMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    PVOID hostVa = MmGetSystemAddressForMdlSafe(
        hostMdl, NormalPagePriority | MdlMappingNoExecute);
    if (hostVa == NULL) {
        MmFreePagesFromMdl(hostMdl);
        ExFreePool(hostMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(hostVa, mdlBytes);

    /* Allocate 16 KiB-aligned MmWriteCombined (fallback MmNonCached) cyclic DMA ring for ADMAC.
     * Backing allocation uses 16 KiB-aligned dma_alloc_bytes (48-64 KiB) while logical ring
     * wrap length is exact dma_buffer_bytes. */
    NTSTATUS status = AppleAudio_AllocUncachedDmaBuffer(
        (dmaLayout.dma_alloc_bytes >= dmaLayout.dma_buffer_bytes)
            ? dmaLayout.dma_alloc_bytes
            : dmaLayout.dma_buffer_bytes,
        &streamCtx->DmaVa,
        &streamCtx->DmaPa,
        &streamCtx->DmaRawAlloc,
        &streamCtx->DmaRawSize,
        &streamCtx->DmaCacheType);
    if (!NT_SUCCESS(status)) {
        MmUnmapLockedPages(hostVa, hostMdl);
        MmFreePagesFromMdl(hostMdl);
        ExFreePool(hostMdl);
        return status;
    }

    PACX_RTPACKET pktArray = (PACX_RTPACKET)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * PacketCount, APPLE_AUDIO_POOL_TAG);
    if (!pktArray) {
        AppleAudio_FreeUncachedDmaBuffer(
            streamCtx->DmaRawAlloc, streamCtx->DmaRawSize, streamCtx->DmaCacheType);
        streamCtx->DmaRawAlloc    = NULL;
        streamCtx->DmaRawSize     = 0U;
        streamCtx->DmaCacheType   = MmNonCached;
        streamCtx->DmaVa          = NULL;
        streamCtx->DmaPa.QuadPart = 0;
        MmUnmapLockedPages(hostVa, hostMdl);
        MmFreePagesFromMdl(hostMdl);
        ExFreePool(hostMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    streamCtx->DmaCommonBuffer  = NULL;
    streamCtx->DmaChannels      = activeDmaCh;
    streamCtx->DmaBufferBytes   = dmaLayout.dma_buffer_bytes;
    streamCtx->PeriodBytes      = dmaLayout.dma_period_bytes;
    streamCtx->DmaPeriodCount   = dmaLayout.dma_period_count;
    streamCtx->PacketDmaBytes   = dmaLayout.packet_dma_bytes;
    streamCtx->ExactPeriodMatch = dmaLayout.exact_period_match ? TRUE : FALSE;
    streamCtx->HostRingMdl      = hostMdl;
    streamCtx->HostRingMdlBytes = mdlBytes;
    streamCtx->HostRingVa       = hostVa;
    streamCtx->HostPacketBytes  = PacketSize;
    streamCtx->PacketCount      = PacketCount;

    for (ULONG i = 0U; i < PacketCount; ++i) {
        ACX_RTPACKET_INIT(&pktArray[i]);
        if (i == 0U) {
            WDF_MEMORY_DESCRIPTOR_INIT_MDL(
                &pktArray[i].RtPacketBuffer,
                hostMdl,
                (ULONG)mdlBytes);
        } else {
            /* Subsequent packets share Packet[0]'s contiguous page-aligned MDL */
            pktArray[i].RtPacketBuffer.Type = WdfMemoryDescriptorTypeInvalid;
        }
        pktArray[i].RtPacketOffset = i * PacketSize;
        pktArray[i].RtPacketSize   = PacketSize;
    }

    ULONG totalRtPkts = (ULONG)InterlockedExchangeAdd(
        &devCtx->TotalRtPacketsAllocated, (LONG)PacketCount) + PacketCount;
    devCtx->LastPacketSize  = PacketSize;
    devCtx->LastPacketCount = PacketCount;
    devCtx->LastPeriodBytes = streamCtx->PeriodBytes;
    devCtx->LastDmaBufBytes = streamCtx->DmaBufferBytes;
    devCtx->LastExactMatch  = streamCtx->ExactPeriodMatch ? 1U : 0U;
    AppleAudio_WriteDiagRegUlong(streamCtx->Device, L"AudioRtPkts", totalRtPkts);
    AppleAudio_PublishDiagTelemetry(devCtx);

    *Packets = pktArray;
    return STATUS_SUCCESS;
}

static VOID AppleAudio_EvtStreamFreeRtPackets(_In_ ACXSTREAM Stream,
                                              _In_ PACX_RTPACKET Packets,
                                              _In_ ULONG PacketCount) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    UNREFERENCED_PARAMETER(PacketCount);

    if (Packets) {
        ExFreePoolWithTag(Packets, APPLE_AUDIO_POOL_TAG);
    }
    AppleAudio_ReleaseStreamBuffers(streamCtx);
}

/* CRITICAL REAL-TIME AUDIO PATH:
 * All speaker render PCM MUST pass through apple_speaker_dsp before entering
 * the ADMAC cyclic ring buffer. Zero floating-point operations (kernel-safe!).
 *
 * NOTE: `Packet` is a 0-based MONOTONICALLY INCREASING packet number (0, 1, 2, ...),
 * NOT modulo PacketCount! Host buffer slot is `Packet % PacketCount`, and DMA ring
 * byte offset is `((Packet - RunStartPacket) * PacketDmaBytes) % DmaBufferBytes`.
 */
static NTSTATUS AppleAudio_EvtStreamSetRenderPacket(_In_ ACXSTREAM Stream,
                                                    _In_ ULONG Packet,
                                                    _In_ ULONG Flags,
                                                    _In_ ULONG EosPacketLength) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);

    if (!streamCtx->HostRingVa || !streamCtx->DmaVa ||
        streamCtx->PacketCount == 0U || streamCtx->HostBlockAlign == 0U ||
        streamCtx->DmaBufferBytes == 0U || streamCtx->PacketDmaBytes == 0U) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* WaveRT late/overrun boundary enforcement while Running:
     *   - Packet < hwCurrentPacket                  -> STATUS_DATA_LATE_ERROR
     *   - Packet >= hwCurrentPacket + ringPackets   -> STATUS_DATA_OVERRUN
     * Claim LastSubmittedRenderPacket under the same HardwareLock acquisition so a
     * concurrent EvtInterruptDpc period-zeroing pass can never clobber this slot
     * while we are writing fresh PCM into it. */
    ULONGLONG runStartPacket = 0ULL;
    {
        NTSTATUS boundStatus = STATUS_SUCCESS;
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        BOOLEAN isRunning       = streamCtx->Running;
        runStartPacket          = streamCtx->RunStartPacket;
        ULONG dmaPeriodCount    = streamCtx->DmaPeriodCount;
        ULONG dmaBufBytes       = streamCtx->DmaBufferBytes;
        ULONG pktDmaBytes       = streamCtx->PacketDmaBytes;
        BOOLEAN exactMatch      = streamCtx->ExactPeriodMatch;
        if (isRunning && !streamCtx->IsHdmi && pktDmaBytes > 0U) {
            ULONGLONG totalBytes = AppleAudio_QueryStreamTotalBytesLocked(devCtx, streamCtx);
            ULONGLONG hwCurrentPacket = totalBytes / (ULONGLONG)pktDmaBytes;
            if ((ULONGLONG)Packet < hwCurrentPacket) {
                boundStatus = STATUS_DATA_LATE_ERROR;
            } else {
                ULONGLONG ringPkts = (exactMatch && dmaPeriodCount > 0U)
                                         ? (ULONGLONG)dmaPeriodCount
                                         : (ULONGLONG)(dmaBufBytes / pktDmaBytes);
                if (ringPkts > 0ULL && (ULONGLONG)Packet >= (hwCurrentPacket + ringPkts)) {
                    boundStatus = STATUS_DATA_OVERRUN;
                }
            }
        }
        if (NT_SUCCESS(boundStatus) && !streamCtx->IsHdmi) {
            if (!streamCtx->HasSubmittedRenderPacket ||
                (ULONGLONG)Packet > streamCtx->LastSubmittedRenderPacket) {
                streamCtx->LastSubmittedRenderPacket = (ULONGLONG)Packet;
            }
            streamCtx->HasSubmittedRenderPacket = TRUE;
        }
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

        if (!NT_SUCCESS(boundStatus)) {
            return boundStatus;
        }
    }

    ULONG hostSlot = Packet % streamCtx->PacketCount;
    const UCHAR *srcPacket =
        (const UCHAR *)streamCtx->HostRingVa + ((SIZE_T)hostSlot * (SIZE_T)streamCtx->HostPacketBytes);
    ULONG numFrames = streamCtx->HostPacketBytes / streamCtx->HostBlockAlign;
    ULONG validFrames = numFrames;
    if ((Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0U &&
        EosPacketLength < streamCtx->HostPacketBytes) {
        validFrames = EosPacketLength / streamCtx->HostBlockAlign;
    }

    ULONGLONG relPkt = ((ULONGLONG)Packet >= runStartPacket)
                           ? ((ULONGLONG)Packet - runStartPacket)
                           : 0ULL;
    ULONG dmaByteOff = (ULONG)((relPkt * (ULONGLONG)streamCtx->PacketDmaBytes) %
                               (ULONGLONG)streamCtx->DmaBufferBytes);

    if (streamCtx->IsHdmi) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        if (!streamCtx->HasSubmittedRenderPacket ||
            (ULONGLONG)Packet > streamCtx->LastSubmittedRenderPacket) {
            streamCtx->LastSubmittedRenderPacket = (ULONGLONG)Packet;
        }
        streamCtx->HasSubmittedRenderPacket = TRUE;
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
        (void)InterlockedIncrement(&devCtx->TotalRenderPacketsSubmitted);
        return STATUS_SUCCESS;
    }

    if (!streamCtx->IsHeadphone) {
        ULONG spkChCount = devCtx->SpeakerDsp.num_channels;
        ULONGLONG outBytes = (ULONGLONG)numFrames * (ULONGLONG)spkChCount *
                             (ULONGLONG)sizeof(int32_t);
        if (!devCtx->SpeakerDspReady || !devCtx->SpeakerAmpsReady ||
            AppleAudio_SpeakerIsEmergencyMuted(devCtx) ||
            spkChCount == 0U || spkChCount > APPLE_AUDIO_MAX_SPEAKERS ||
            outBytes > (ULONGLONG)streamCtx->DmaBufferBytes) {
            /* Fail-closed safety invariant: NEVER output unguarded PCM to speaker TDM ring */
            AppleAudio_ZeroUncachedDmaRing(
                streamCtx->DmaVa, streamCtx->DmaBufferBytes, dmaByteOff, streamCtx->PacketDmaBytes);
        } else {
            /* Stage through L1-cached stack chunks via freestanding Q31 Speaker DSP pump
             * under SpeakerDspLock (serializes against concurrent volume/mute/watchdog updates
             * so biquad/limiter/ramp state is 100% packet-atomic), then drain write-combining
             * stores to System DRAM via ARM64 DSB SY before non-coherent ADMAC reads them. */
            int32_t spkChunk[32 * APPLE_AUDIO_MAX_SPEAKERS];
            ULONG done = 0U;
            ULONG curDmaOff = dmaByteOff;
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            while (done < numFrames) {
                ULONG chunk = numFrames - done;
                if (chunk > 32U) {
                    chunk = 32U;
                }
                ULONG chunkValid = (done < validFrames)
                                       ? (((validFrames - done) < chunk) ? (validFrames - done) : chunk)
                                       : 0U;
                uint32_t writtenBytes = 0U;
                const UCHAR *chunkSrc = srcPacket + ((SIZE_T)done * (SIZE_T)streamCtx->HostBlockAlign);
                (void)apple_audio_pump_render_packet_to_speakers(
                    &devCtx->SpeakerDsp,
                    &devCtx->SpeakerVolMute,
                    (const uint8_t *)chunkSrc,
                    chunk,
                    chunkValid,
                    streamCtx->HostChannels,
                    streamCtx->BitsPerSample,
                    streamCtx->IsFloat32 ? true : false,
                    spkChunk,
                    (uint32_t)sizeof(spkChunk),
                    &writtenBytes);
                if (writtenBytes > 0U) {
                    if (devCtx->El2AopAudioMode) {
                        apple_audio_pack_m4_s24_in_32(spkChunk, writtenBytes / (uint32_t)sizeof(int32_t));
                    }
                    AppleAudio_WriteUncachedDmaRingNoFence(
                        streamCtx->DmaVa,
                        streamCtx->DmaBufferBytes,
                        curDmaOff,
                        spkChunk,
                        writtenBytes);
                    curDmaOff = (curDmaOff + writtenBytes) % streamCtx->DmaBufferBytes;
                }
                done += chunk;
            }
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            /* Full System DSB SY drains MmWriteCombined burst stores to DRAM for non-coherent ADMAC */
            AppleAudio_DmaFullBarrier();
        }
    } else {
        /* Headphone route: stereo Q31 PCM to CS42L84/CS42L83 I2S DMA slot */
        ULONGLONG outBytes = (ULONGLONG)numFrames * 2ULL * (ULONGLONG)sizeof(int32_t);
        if (outBytes > (ULONGLONG)streamCtx->DmaBufferBytes) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        BOOLEAN hpMuted = TRUE;
        int32_t relL = APPLE_DSP_Q30_ONE;
        int32_t relR = APPLE_DSP_Q30_ONE;
        {
            KIRQL hpIrql;
            KeAcquireSpinLock(&devCtx->HeadphoneVolLock, &hpIrql);
            hpMuted = (apple_audio_vol_is_all_muted(&devCtx->HeadphoneVolMute) ||
                       apple_audio_vol_effective_gain_q30(&devCtx->HeadphoneVolMute) <= 0)
                          ? TRUE
                          : FALSE;
            if (!hpMuted) {
                relL = apple_audio_vol_channel_rel_gain_q30(&devCtx->HeadphoneVolMute, 0U);
                relR = apple_audio_vol_channel_rel_gain_q30(&devCtx->HeadphoneVolMute, 1U);
            }
            KeReleaseSpinLock(&devCtx->HeadphoneVolLock, hpIrql);
        }
        if (hpMuted) {
            AppleAudio_ZeroUncachedDmaRing(
                streamCtx->DmaVa, streamCtx->DmaBufferBytes, dmaByteOff, (ULONG)outBytes);
        } else {
            int32_t hpChunk[32 * 2];
            ULONG done = 0U;
            ULONG curDmaOff = dmaByteOff;
            while (done < numFrames) {
                ULONG chunk = numFrames - done;
                if (chunk > 32U) {
                    chunk = 32U;
                }
                for (ULONG f = 0U; f < chunk; ++f) {
                    ULONG absFrame = done + f;
                    int32_t l = 0;
                    int32_t r = 0;
                    if (absFrame < validFrames) {
                        if (streamCtx->HostChannels == 1U) {
                            int32_t m = AppleAudio_ReadHostSampleAsQ31(
                                srcPacket, absFrame, streamCtx->BitsPerSample, streamCtx->IsFloat32);
                            l = m;
                            r = m;
                        } else {
                            l = AppleAudio_ReadHostSampleAsQ31(
                                srcPacket, absFrame * 2U, streamCtx->BitsPerSample, streamCtx->IsFloat32);
                            r = AppleAudio_ReadHostSampleAsQ31(
                                srcPacket, absFrame * 2U + 1U, streamCtx->BitsPerSample, streamCtx->IsFloat32);
                        }
                        if (relL != APPLE_DSP_Q30_ONE) {
                            l = AppleAudio_ApplyGainQ30(l, relL, (relL <= 0) ? TRUE : FALSE);
                        }
                        if (relR != APPLE_DSP_Q30_ONE) {
                            r = AppleAudio_ApplyGainQ30(r, relR, (relR <= 0) ? TRUE : FALSE);
                        }
                    }
                    hpChunk[f * 2U]      = l;
                    hpChunk[f * 2U + 1U] = r;
                }
                ULONG chunkBytes = chunk * 2U * (ULONG)sizeof(int32_t);
                AppleAudio_WriteUncachedDmaRingNoFence(
                    streamCtx->DmaVa, streamCtx->DmaBufferBytes, curDmaOff, hpChunk, chunkBytes);
                curDmaOff = (curDmaOff + chunkBytes) % streamCtx->DmaBufferBytes;
                done += chunk;
            }
            /* Full System DSB SY drains MmWriteCombined burst stores to DRAM for non-coherent ADMAC */
            AppleAudio_DmaFullBarrier();
        }
    }

    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
        if (!streamCtx->HasSubmittedRenderPacket ||
            (ULONGLONG)Packet > streamCtx->LastSubmittedRenderPacket) {
            streamCtx->LastSubmittedRenderPacket = (ULONGLONG)Packet;
        }
        streamCtx->HasSubmittedRenderPacket = TRUE;
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
    }
    /* Lock-free telemetry counter only — NEVER perform registry I/O on RT path! */
    (void)InterlockedIncrement(&devCtx->TotalRenderPacketsSubmitted);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamGetCapturePacket(_In_ ACXSTREAM Stream,
                                                     _Out_ PULONG LastCapturePacket,
                                                     _Out_ PULONGLONG QPCPacketStart,
                                                     _Out_ PBOOLEAN MoreData) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);

    if (!streamCtx->HostRingVa || !streamCtx->DmaVa ||
        streamCtx->PacketCount == 0U || streamCtx->HostBlockAlign == 0U ||
        streamCtx->DmaBufferBytes == 0U || streamCtx->PacketDmaBytes == 0U) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    BOOLEAN useAop = streamCtx->UseAopAdmac;
    ULONGLONG totalBytes = 0ULL;
    ULONGLONG pkt = 0ULL;
    BOOLEAN moreData = FALSE;

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    if (streamCtx->ExactPeriodMatch &&
        ((useAop && devCtx->AopInterrupt != NULL) || (!useAop && devCtx->AdmacInterrupt != NULL))) {
        /* Exact 1:1 period match with active ADMAC IRQ: advance strictly on drained
         * DESC_DONE report boundaries matching AdvanceStreamOnDpcLocked so we never
         * read a partially-written RX DMA period at t=0 before hardware writes DRAM. */
        ULONGLONG completedBytes = streamCtx->RunStartBytes;
        if (streamCtx->Running && streamCtx->AdmacChannel < ADMAC_MAX_CHANNELS) {
            if (useAop) {
                if (devCtx->AopAdmacReady && devCtx->AopMicPowered) {
                    WdfInterruptAcquireLock(devCtx->AopInterrupt);
                    const apple_admac_chan_t *chan = &devCtx->AdmacAop.rx[streamCtx->AdmacChannel];
                    ULONGLONG admacCompleted =
                        (chan->total_bytes_completed >= streamCtx->AdmacBytesAtRunStart)
                            ? (chan->total_bytes_completed - streamCtx->AdmacBytesAtRunStart)
                            : 0ULL;
                    completedBytes = streamCtx->RunStartBytes + admacCompleted;
                    WdfInterruptReleaseLock(devCtx->AopInterrupt);
                }
            } else if (!devCtx->El2AopAudioMode || devCtx->AopBasePowered) {
                WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
                const apple_admac_chan_t *chan = &devCtx->Admac.rx[streamCtx->AdmacChannel];
                ULONGLONG admacCompleted =
                    (chan->total_bytes_completed >= streamCtx->AdmacBytesAtRunStart)
                        ? (chan->total_bytes_completed - streamCtx->AdmacBytesAtRunStart)
                        : 0ULL;
                completedBytes = streamCtx->RunStartBytes + admacCompleted;
                WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
            }
        }
        if (completedBytes < streamCtx->LastReportedTotalBytes) {
            completedBytes = streamCtx->LastReportedTotalBytes;
        } else {
            streamCtx->LastReportedTotalBytes = completedBytes;
        }
        totalBytes = completedBytes;
    } else {
        if (useAop && devCtx->AopInterrupt == NULL && streamCtx->Running &&
            devCtx->AopAdmacReady && devCtx->AopMicPowered) {
            uint32_t txm = 0U, rxm = 0U;
            (void)apple_admac_handle_irq(&devCtx->AdmacAop, &txm, &rxm);
        }
        totalBytes = AppleAudio_QueryStreamTotalBytesLocked(devCtx, streamCtx);
    }
    ULONGLONG completedPkts = totalBytes / (ULONGLONG)streamCtx->PacketDmaBytes;
    if (completedPkts > streamCtx->CompletedPacketCount) {
        streamCtx->CompletedPacketCount = completedPkts;
    }
    if (streamCtx->NextCaptureReadPacket >= streamCtx->CompletedPacketCount) {
        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
        *LastCapturePacket = 0U;
        *QPCPacketStart    = 0ULL;
        *MoreData          = FALSE;
        return STATUS_DEVICE_NOT_READY;
    }
    if ((streamCtx->CompletedPacketCount - streamCtx->NextCaptureReadPacket) >
        (ULONGLONG)streamCtx->PacketCount) {
        streamCtx->NextCaptureReadPacket =
            streamCtx->CompletedPacketCount - (ULONGLONG)streamCtx->PacketCount;
    }
    pkt = streamCtx->NextCaptureReadPacket++;
    moreData = (streamCtx->NextCaptureReadPacket < streamCtx->CompletedPacketCount) ? TRUE : FALSE;
    streamCtx->CurrentPacketIndex = pkt;
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    /* Ensure HostRingVa contains converted audio for `pkt`. If EvtAopInterruptDpc /
     * EvtInterruptDpc already materialized `pkt`, this returns immediately without
     * re-processing AopBeamformer state. */
    if (!AppleAudio_MaterializeCapturePacket(devCtx, streamCtx, pkt, 0ULL)) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    ULONGLONG pktStartQpc = 0ULL;
    {
        ULONG hostSlot = (ULONG)(pkt % (ULONGLONG)streamCtx->PacketCount);
        KIRQL capIrql;
        KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
        if (hostSlot < 64U && streamCtx->HasCapturePacketStartQpc[hostSlot]) {
            pktStartQpc = streamCtx->CapturePacketStartQpc[hostSlot];
        }
        KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
    }
    if (pktStartQpc == 0ULL) {
        ULONGLONG nowQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
        ULONGLONG pktTicks = 0ULL;
        if (devCtx->QpcFreq > 0ULL && streamCtx->SampleRateHz > 0U && streamCtx->HostBlockAlign > 0U) {
            ULONGLONG framesPerPkt = (ULONGLONG)(streamCtx->HostPacketBytes / streamCtx->HostBlockAlign);
            pktTicks = (framesPerPkt * devCtx->QpcFreq) / (ULONGLONG)streamCtx->SampleRateHz;
        }
        pktStartQpc = (nowQpc > pktTicks) ? (nowQpc - pktTicks) : nowQpc;
    }

    (void)InterlockedIncrement(&devCtx->TotalCapturePacketsRead);
    *LastCapturePacket = (ULONG)pkt;
    *QPCPacketStart    = pktStartQpc;
    *MoreData          = moreData;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamGetCurrentPacket(_In_ ACXSTREAM Stream,
                                                     _Out_ PULONG CurrentPacket) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);

    if (CurrentPacket == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    ULONGLONG totalBytes = AppleAudio_QueryStreamTotalBytesLocked(devCtx, streamCtx);
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    /* Per ACX contract, CurrentPacket is the 0-based MONOTONIC packet number
     * currently being rendered/captured (0, 1, 2, 3, ...), NOT modulo PacketCount! */
    if (streamCtx->PacketDmaBytes > 0U) {
        *CurrentPacket = (ULONG)(totalBytes / (ULONGLONG)streamCtx->PacketDmaBytes);
    } else {
        *CurrentPacket = (ULONG)streamCtx->CompletedPacketCount;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtStreamGetPresentationPosition(_In_ ACXSTREAM Stream,
                                                            _Out_ PULONGLONG PositionInBlocks,
                                                            _Out_ PULONGLONG QPCPosition) {
    PAPPLE_STREAM_CONTEXT streamCtx = AppleAudioGetStreamContext(Stream);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(streamCtx->Device);

    if (PositionInBlocks == NULL || QPCPosition == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    ULONGLONG totalBytes = AppleAudio_QueryStreamTotalBytesLocked(devCtx, streamCtx);
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    ULONG dmaFrameBytes = (streamCtx->DmaChannels > 0U)
                              ? (streamCtx->DmaChannels * (ULONG)sizeof(int32_t))
                              : (2U * (ULONG)sizeof(int32_t));
    ULONGLONG frames = totalBytes / (ULONGLONG)dmaFrameBytes;
    streamCtx->FramesPresented = frames;
    *PositionInBlocks = frames;
    *QPCPosition      = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtCircuitCreateStream(_In_ WDFDEVICE Device,
                                                  _In_ ACXCIRCUIT Circuit,
                                                  _In_ ACXPIN Pin,
                                                  _In_ PACXSTREAM_INIT StreamInit,
                                                  _In_ ACXDATAFORMAT StreamFormat,
                                                  _In_ const GUID *SignalProcessingMode,
                                                  _In_ ACXOBJECTBAG VarArguments) {
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    PAPPLE_CIRCUIT_CONTEXT circCtx = AppleAudioGetCircuitContext(Circuit);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);

    /* Reject unsupported sample rates (e.g. 96 kHz, 44.1 kHz) BEFORE creating the stream:
     * MCA, SN012776, SpeakerDsp, and AopBeamformer are configured strictly for 48 kHz! */
    if (StreamFormat != NULL) {
        PWAVEFORMATEXTENSIBLE wfex = AcxDataFormatGetWaveFormatExtensible(StreamFormat);
        if (wfex != NULL) {
            if (wfex->Format.nSamplesPerSec != APPLE_AUDIO_DEFAULT_RATE) {
                return STATUS_NOT_SUPPORTED;
            }
            if (wfex->Format.nChannels != 1U && wfex->Format.nChannels != 2U) {
                return STATUS_NOT_SUPPORTED;
            }
            if (wfex->Format.wBitsPerSample != 16U &&
                wfex->Format.wBitsPerSample != 24U &&
                wfex->Format.wBitsPerSample != 32U) {
                return STATUS_NOT_SUPPORTED;
            }
        }
    }

    ACX_STREAM_CALLBACKS streamCbs;
    ACX_STREAM_CALLBACKS_INIT(&streamCbs);
    streamCbs.EvtAcxStreamPrepareHardware = AppleAudio_EvtStreamPrepareHardware;
    streamCbs.EvtAcxStreamReleaseHardware = AppleAudio_EvtStreamReleaseHardware;
    streamCbs.EvtAcxStreamRun             = AppleAudio_EvtStreamRun;
    streamCbs.EvtAcxStreamPause           = AppleAudio_EvtStreamPause;

    NTSTATUS status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCbs);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ACX_RT_STREAM_CALLBACKS rtCbs;
    ACX_RT_STREAM_CALLBACKS_INIT(&rtCbs);
    rtCbs.EvtAcxStreamGetHwLatency             = AppleAudio_EvtStreamGetHwLatency;
    rtCbs.EvtAcxStreamAllocateRtPackets        = AppleAudio_EvtStreamAllocateRtPackets;
    rtCbs.EvtAcxStreamFreeRtPackets            = AppleAudio_EvtStreamFreeRtPackets;
    rtCbs.EvtAcxStreamGetCurrentPacket         = AppleAudio_EvtStreamGetCurrentPacket;
    rtCbs.EvtAcxStreamGetPresentationPosition  = AppleAudio_EvtStreamGetPresentationPosition;
    if (circCtx->IsRender) {
        rtCbs.EvtAcxStreamSetRenderPacket      = AppleAudio_EvtStreamSetRenderPacket;
    } else {
        rtCbs.EvtAcxStreamGetCapturePacket     = AppleAudio_EvtStreamGetCapturePacket;
    }

    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCbs);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Advertise event-driven WaveRT notification support so KSPROPERTY_RTAUDIO_QUERY_NOTIFICATION_SUPPORT
     * returns TRUE matching AppleAudio.inf PKEY_AudioEndpoint_Supports_EventDriven_Mode = 1 and our
     * ADMAC IRQ DPC AcxRtStreamNotifyPacketComplete() calls! */
    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_STREAM_CONTEXT);
    attrs.EvtCleanupCallback = AppleAudio_EvtStreamCleanup;

    ACXSTREAM stream = NULL;
    status = AcxRtStreamCreate(Device, Circuit, &attrs, &StreamInit, &stream);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PAPPLE_STREAM_CONTEXT sCtx = AppleAudioGetStreamContext(stream);
    sCtx->Device              = Device;
    sCtx->Stream              = stream;
    sCtx->IsRender            = circCtx->IsRender;
    sCtx->IsHeadphone         = circCtx->IsHeadphone;
    sCtx->IsHdmi              = circCtx->IsHdmi;
    sCtx->UseIopAudio         = FALSE;
    sCtx->IopStreamId         = 0U;
    sCtx->IopFramesAtRunStart = 0ULL;
    sCtx->SampleRateHz       = devCtx->SampleRateHz;
    sCtx->BitsPerSample      = 16U;
    sCtx->ValidBitsPerSample = 16U;
    sCtx->IsFloat32          = FALSE;
    sCtx->HostChannels       = 2U;
    sCtx->HostBlockAlign     = 4U;

    if (circCtx->IsRender) {
        sCtx->UseAopAdmac  = FALSE;
        sCtx->AdmacChannel = circCtx->IsHeadphone
                                 ? apple_admac_headphone_tx_ch_for_soc(devCtx->SocProfile)
                                 : APPLE_T8112_ADMAC_SPK_TX_CH;
        sCtx->DmaChannels  = circCtx->IsHeadphone
                                 ? 2U
                                 : ((devCtx->Mca.speaker_channels > 0U) ? devCtx->Mca.speaker_channels : 2U);
    } else {
        apple_audio_capture_route_t effectiveCap =
            AppleAudio_ResolveCaptureRoute(devCtx, devCtx->ActiveCaptureRoute);
        devCtx->ActiveCaptureRoute = effectiveCap;
        BOOLEAN useAop = (effectiveCap == APPLE_AUD_CAP_DMIC && devCtx->AopAdmacReady)
                             ? TRUE
                             : FALSE;
        sCtx->UseAopAdmac  = useAop;
        sCtx->AdmacChannel = useAop
                                 ? apple_admac_aop_rx_ch_for_soc(devCtx->SocProfile)
                                 : ((effectiveCap == APPLE_AUD_CAP_HEADSET_MIC)
                                        ? apple_admac_headset_rx_ch_for_soc(devCtx->SocProfile)
                                        : MCA_CLUSTER_DMIC);
        sCtx->DmaChannels  = useAop ? APPLE_AUDIO_MAX_DMIC_CH : 2U;
    }

    if (StreamFormat != NULL) {
        PWAVEFORMATEXTENSIBLE wfex = AcxDataFormatGetWaveFormatExtensible(StreamFormat);
        if (wfex != NULL) {
            sCtx->SampleRateHz = wfex->Format.nSamplesPerSec;
            if (wfex->Format.nChannels == 1U || wfex->Format.nChannels == 2U) {
                sCtx->HostChannels = wfex->Format.nChannels;
            }
            if (wfex->Format.wBitsPerSample == 16U ||
                wfex->Format.wBitsPerSample == 24U ||
                wfex->Format.wBitsPerSample == 32U) {
                sCtx->BitsPerSample = wfex->Format.wBitsPerSample;
                sCtx->ValidBitsPerSample = wfex->Format.wBitsPerSample;
            }
            if (wfex->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                wfex->Samples.wValidBitsPerSample > 0U &&
                wfex->Samples.wValidBitsPerSample <= sCtx->BitsPerSample) {
                sCtx->ValidBitsPerSample = wfex->Samples.wValidBitsPerSample;
            }
            if (wfex->Format.nBlockAlign > 0U) {
                sCtx->HostBlockAlign = wfex->Format.nBlockAlign;
            } else {
                sCtx->HostBlockAlign = sCtx->HostChannels * (sCtx->BitsPerSample / 8U);
            }
            if (wfex->Format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                (wfex->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                 RtlEqualMemory(&wfex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)))) {
                sCtx->IsFloat32 = TRUE;
            }
        }
    }
    ULONG streamCount = (ULONG)InterlockedIncrement(&devCtx->TotalStreamsCreated);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioStreamCount", streamCount);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * ACX Volume, Mute, Jack Detect & Pin Data Format Callbacks
 * ========================================================================== */

/* Synchronize Q31 Speaker Protection DSP gain/mute and SN012776 amp state
 * with current SpeakerVolMute after any Volume or Mute property change.
 * Caller MUST hold DevCtx->CodecStateMutex at PASSIVE_LEVEL! */
static VOID AppleAudio_SyncSpeakerDspAndAmpsFromVolumeLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    BOOLEAN allMuted = TRUE;
    uint32_t tripFlags = SPEAKER_TRIP_NONE;
    {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        allMuted = apple_audio_vol_is_all_muted(&DevCtx->SpeakerVolMute) ? TRUE : FALSE;
        DevCtx->MutedByUser = allMuted;
        if (DevCtx->SpeakerDspReady) {
            int32_t gainQ30 = apple_audio_vol_effective_gain_q30(&DevCtx->SpeakerVolMute);
            (void)apple_speaker_dsp_set_master_gain(&DevCtx->SpeakerDsp, gainQ30);
            (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, allMuted ? true : false);
            tripFlags = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
        }
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }

    /* If user unmuted or raised volume above -96 dB while a speaker stream is already
     * running (e.g. stream started while muted so SN012776 soft_start was skipped),
     * soft-start amps cleanly now! */
    if (!allMuted &&
        DevCtx->SpeakerDspReady &&
        DevCtx->SpeakerAmpsReady &&
        !AppleAudio_SpeakerIsEmergencyMuted(DevCtx) &&
        tripFlags == SPEAKER_TRIP_NONE &&
        InterlockedCompareExchange(&DevCtx->DiagActive, 0, 0) == 0) {
        BOOLEAN spkRunning = FALSE;
        KIRQL oldIrql;
        KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
        spkRunning = (DevCtx->ActiveRenderStream != NULL &&
                      DevCtx->ActiveRenderStream->Running)
                         ? TRUE
                         : FALSE;
        KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

        if (spkRunning) {
            if (AppleAudio_SpeakerAnyAmpMuted(DevCtx)) {
                {
                    KIRQL dspIrql;
                    KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                    (void)apple_speaker_dsp_start_fade_in(&DevCtx->SpeakerDsp);
                    KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
                }
                if (AppleAudio_SpeakerSoftStart(DevCtx, SN012776_DVC_DEFAULT_SAFE) != APPLE_AUD_OK) {
                    KIRQL dspIrql;
                    KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                    (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
                    KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
                }
            }
        }
    }
}

static NTSTATUS AppleAudio_EvtMuteAssignState(_In_ ACXMUTE Mute,
                                              _In_ ULONG Channel,
                                              _In_ ULONG State) {
    PAPPLE_ELEMENT_CONTEXT eCtx = AppleAudioGetElementContext(Mute);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(eCtx->Device);
    bool muted = (State != 0U);

    if (eCtx->IsRender && eCtx->IsHdmi) {
        if (apple_audio_mute_set(&devCtx->HdmiVolMute, Channel, muted) != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        devCtx->HdmiMutedByUser = apple_audio_vol_is_all_muted(&devCtx->HdmiVolMute) ? TRUE : FALSE;
    } else if (eCtx->IsRender && eCtx->IsHeadphone) {
        apple_aud_status_t hpSt;
        BOOLEAN allMuted = TRUE;
        {
            KIRQL hpIrql;
            KeAcquireSpinLock(&devCtx->HeadphoneVolLock, &hpIrql);
            hpSt = apple_audio_mute_set(&devCtx->HeadphoneVolMute, Channel, muted);
            if (hpSt == APPLE_AUD_OK) {
                allMuted = apple_audio_vol_is_all_muted(&devCtx->HeadphoneVolMute) ? TRUE : FALSE;
            }
            KeReleaseSpinLock(&devCtx->HeadphoneVolLock, hpIrql);
        }
        if (hpSt != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        devCtx->HeadphoneMutedByUser = allMuted;
        (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        if (devCtx->HeadphoneCodecReady) {
            uint8_t hpTarget = AppleAudio_ReadHeadphoneVolCodeLocked(
                devCtx, devCtx->HeadphoneCodec.uses_16bit_regs ? TRUE : FALSE);
            (void)apple_cs42l84_set_volume_ramped(&devCtx->HeadphoneCodec, hpTarget);
            InterlockedExchange(&devCtx->Cs42DiagDirty, 1);
        }
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
    } else if (eCtx->IsRender) {
        apple_aud_status_t muteSt;
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            muteSt = apple_audio_mute_set(&devCtx->SpeakerVolMute, Channel, muted);
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
        }
        if (muteSt != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        AppleAudio_SyncSpeakerDspAndAmpsFromVolumeLocked(devCtx);
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
        AppleAudio_WriteDiagRegUlong(eCtx->Device, L"AudioLastMute", devCtx->MutedByUser ? 1U : 0U);
    } else {
        apple_aud_status_t capSt;
        BOOLEAN allMuted;
        {
            KIRQL capIrql;
            KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
            capSt = apple_audio_mute_set(&devCtx->CaptureVolMute, Channel, muted);
            allMuted = apple_audio_vol_is_all_muted(&devCtx->CaptureVolMute) ? TRUE : FALSE;
            KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
        }
        if (capSt != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        devCtx->CaptureMutedByUser = allMuted;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtMuteRetrieveState(_In_ ACXMUTE Mute,
                                                _In_ ULONG Channel,
                                                _Out_ PULONG State) {
    if (State == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    PAPPLE_ELEMENT_CONTEXT eCtx = AppleAudioGetElementContext(Mute);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(eCtx->Device);

    bool muted = false;
    apple_aud_status_t st = APPLE_AUD_OK;
    if (eCtx->IsRender && eCtx->IsHdmi) {
        st = apple_audio_mute_get(&devCtx->HdmiVolMute, Channel, &muted);
    } else if (eCtx->IsRender && eCtx->IsHeadphone) {
        KIRQL hpIrql;
        KeAcquireSpinLock(&devCtx->HeadphoneVolLock, &hpIrql);
        st = apple_audio_mute_get(&devCtx->HeadphoneVolMute, Channel, &muted);
        KeReleaseSpinLock(&devCtx->HeadphoneVolLock, hpIrql);
    } else if (eCtx->IsRender) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        st = apple_audio_mute_get(&devCtx->SpeakerVolMute, Channel, &muted);
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    } else {
        KIRQL capIrql;
        KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
        st = apple_audio_mute_get(&devCtx->CaptureVolMute, Channel, &muted);
        KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
    }
    if (st != APPLE_AUD_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    *State = muted ? 1U : 0U;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtVolumeAssignLevel(_In_ ACXVOLUME Volume,
                                                _In_ ULONG Channel,
                                                _In_ LONG VolumeLevel) {
    PAPPLE_ELEMENT_CONTEXT eCtx = AppleAudioGetElementContext(Volume);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(eCtx->Device);

    if (eCtx->IsRender && eCtx->IsHdmi) {
        if (apple_audio_vol_set(&devCtx->HdmiVolMute, Channel, (int32_t)VolumeLevel) != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        int32_t ch0 = devCtx->HdmiVolMute.level_db_q16[0];
        int32_t ch1 = devCtx->HdmiVolMute.level_db_q16[1];
        devCtx->HdmiVolumeDbScaled = (LONG)((ch0 >= ch1) ? ch0 : ch1);
    } else if (eCtx->IsRender && eCtx->IsHeadphone) {
        apple_aud_status_t hpSt;
        int32_t ch0 = 0, ch1 = 0;
        BOOLEAN allMuted = TRUE;
        {
            KIRQL hpIrql;
            KeAcquireSpinLock(&devCtx->HeadphoneVolLock, &hpIrql);
            hpSt = apple_audio_vol_set(&devCtx->HeadphoneVolMute, Channel, (int32_t)VolumeLevel);
            if (hpSt == APPLE_AUD_OK) {
                ch0 = devCtx->HeadphoneVolMute.level_db_q16[0];
                ch1 = devCtx->HeadphoneVolMute.level_db_q16[1];
                allMuted = apple_audio_vol_is_all_muted(&devCtx->HeadphoneVolMute) ? TRUE : FALSE;
            }
            KeReleaseSpinLock(&devCtx->HeadphoneVolLock, hpIrql);
        }
        if (hpSt != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        int32_t masterDb = (ch0 >= ch1) ? ch0 : ch1;
        devCtx->HeadphoneVolumeDbScaled = (LONG)masterDb;

        /* Apply to CS42L84 headphone DAC (0.5 dB/code attenuation + -12 dB analog headroom) */
        (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        if (devCtx->HeadphoneCodecReady) {
            uint8_t code = AppleAudio_ReadHeadphoneVolCodeLocked(
                devCtx, devCtx->HeadphoneCodec.uses_16bit_regs ? TRUE : FALSE);
            if (!allMuted &&
                (devCtx->HeadphoneCodec.jack_state != CS42L84_JACK_NONE ||
                 (devCtx->HeadphoneCodec.stream_use & CS42L84_STREAM_PLAYBACK) != 0U)) {
                (void)apple_cs42l84_set_volume_ramped(&devCtx->HeadphoneCodec, code);
                InterlockedExchange(&devCtx->Cs42DiagDirty, 1);
            } else {
                devCtx->HeadphoneCodec.target_vol = code;
            }
        }
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
    } else if (eCtx->IsRender) {
        apple_aud_status_t volSt;
        int32_t ch0 = 0, ch1 = 0;
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            volSt = apple_audio_vol_set(&devCtx->SpeakerVolMute, Channel, (int32_t)VolumeLevel);
            if (volSt == APPLE_AUD_OK) {
                ch0 = devCtx->SpeakerVolMute.level_db_q16[0];
                ch1 = devCtx->SpeakerVolMute.level_db_q16[1];
            }
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
        }
        if (volSt != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        devCtx->VolumeDbScaled = (LONG)((ch0 >= ch1) ? ch0 : ch1);

        /* Apply to Speaker Protection DSP (strictly capped <= 0 dB Q30_ONE) and
         * unmute amps if volume rose above -96 dB while a speaker stream is running. */
        (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        AppleAudio_SyncSpeakerDspAndAmpsFromVolumeLocked(devCtx);
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
        AppleAudio_WriteDiagRegUlong(eCtx->Device, L"AudioLastVolDb", (ULONG)devCtx->VolumeDbScaled);
    } else {
        apple_aud_status_t capSt;
        LONG ch0 = 0;
        {
            KIRQL capIrql;
            KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
            capSt = apple_audio_vol_set(&devCtx->CaptureVolMute, Channel, (int32_t)VolumeLevel);
            if (capSt == APPLE_AUD_OK) {
                ch0 = (LONG)devCtx->CaptureVolMute.level_db_q16[0];
            }
            KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
        }
        if (capSt != APPLE_AUD_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        devCtx->CaptureVolumeDbScaled = ch0;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtVolumeRetrieveLevel(_In_ ACXVOLUME Volume,
                                                  _In_ ULONG Channel,
                                                  _Out_ PLONG VolumeLevel) {
    if (VolumeLevel == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    PAPPLE_ELEMENT_CONTEXT eCtx = AppleAudioGetElementContext(Volume);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(eCtx->Device);

    int32_t lvl = 0;
    apple_aud_status_t st = APPLE_AUD_OK;
    if (eCtx->IsRender && eCtx->IsHdmi) {
        st = apple_audio_vol_get(&devCtx->HdmiVolMute, Channel, &lvl);
    } else if (eCtx->IsRender && eCtx->IsHeadphone) {
        KIRQL hpIrql;
        KeAcquireSpinLock(&devCtx->HeadphoneVolLock, &hpIrql);
        st = apple_audio_vol_get(&devCtx->HeadphoneVolMute, Channel, &lvl);
        KeReleaseSpinLock(&devCtx->HeadphoneVolLock, hpIrql);
    } else if (eCtx->IsRender) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        st = apple_audio_vol_get(&devCtx->SpeakerVolMute, Channel, &lvl);
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    } else {
        KIRQL capIrql;
        KeAcquireSpinLock(&devCtx->CaptureDspLock, &capIrql);
        st = apple_audio_vol_get(&devCtx->CaptureVolMute, Channel, &lvl);
        KeReleaseSpinLock(&devCtx->CaptureDspLock, capIrql);
    }
    if (st != APPLE_AUD_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    *VolumeLevel = (LONG)lvl;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_EvtJackRetrievePresence(_In_ ACXJACK Jack,
                                                   _Out_ PBOOLEAN IsConnected) {
    PAPPLE_JACK_CONTEXT jCtx = AppleAudioGetJackContext(Jack);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(jCtx->Device);

    if (jCtx->JackKind == APPLE_JACK_KIND_HEADPHONE) {
        *IsConnected = (devCtx->HeadphoneCodecReady &&
                        devCtx->HeadphoneCodec.jack_state != CS42L84_JACK_NONE)
                           ? TRUE
                           : FALSE;
    } else if (jCtx->JackKind == APPLE_JACK_KIND_HDMI_DP) {
        *IsConnected = devCtx->HdmiAudio.connected ? TRUE : FALSE;
    } else {
        /* Integrated speakers and built-in 3-mic array / headset mic are always present */
        *IsConnected = TRUE;
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * ACX Data Format List Builder (48 kHz: 16/24/32-bit PCM & 32-bit Float, Stereo/Mono)
 * ========================================================================== */

static VOID AppleAudio_InitWaveFormatExt(_Out_ PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt,
                                         _In_ ULONG SampleRate,
                                         _In_ USHORT Channels,
                                         _In_ USHORT ContainerBits,
                                         _In_ USHORT ValidBits,
                                         _In_ BOOLEAN IsFloat) {
    RtlZeroMemory(Fmt, sizeof(*Fmt));
    Fmt->DataFormat.FormatSize  = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Fmt->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Fmt->DataFormat.SubFormat   = IsFloat ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
    Fmt->DataFormat.Specifier   = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    USHORT blockAlign = (USHORT)(Channels * (ContainerBits / 8U));
    Fmt->WaveFormatExt.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    Fmt->WaveFormatExt.Format.nChannels       = Channels;
    Fmt->WaveFormatExt.Format.nSamplesPerSec  = SampleRate;
    Fmt->WaveFormatExt.Format.nAvgBytesPerSec = SampleRate * (ULONG)blockAlign;
    Fmt->WaveFormatExt.Format.nBlockAlign     = blockAlign;
    Fmt->WaveFormatExt.Format.wBitsPerSample  = ContainerBits;
    Fmt->WaveFormatExt.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    Fmt->WaveFormatExt.Samples.wValidBitsPerSample = ValidBits;
    Fmt->WaveFormatExt.dwChannelMask = (Channels == 1U) ? KSAUDIO_SPEAKER_MONO : KSAUDIO_SPEAKER_STEREO;
    Fmt->WaveFormatExt.SubFormat     = IsFloat ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
}

typedef struct _APPLE_FORMAT_SPEC {
    ULONG   SampleRate;
    USHORT  Channels;
    USHORT  ContainerBits;
    USHORT  ValidBits;
    BOOLEAN IsFloat;
} APPLE_FORMAT_SPEC;

static const APPLE_FORMAT_SPEC g_AppleSupportedFormats[] = {
    /* Default (index 0): 48 kHz 16-bit PCM stereo */
    { 48000U, 2U, 16U, 16U, FALSE },
    /* 48 kHz 24-bit PCM (in 32-bit container) stereo */
    { 48000U, 2U, 32U, 24U, FALSE },
    /* 48 kHz 32-bit PCM stereo */
    { 48000U, 2U, 32U, 32U, FALSE },
    /* 48 kHz 32-bit IEEE float stereo */
    { 48000U, 2U, 32U, 32U, TRUE  },
    /* 48 kHz 16-bit PCM mono */
    { 48000U, 1U, 16U, 16U, FALSE },
    /* 48 kHz 24-bit PCM (in 32-bit container) mono */
    { 48000U, 1U, 32U, 24U, FALSE },
    /* 48 kHz 32-bit PCM mono */
    { 48000U, 1U, 32U, 32U, FALSE },
    /* 48 kHz 32-bit IEEE float mono */
    { 48000U, 1U, 32U, 32U, TRUE  },
};

static NTSTATUS AppleAudio_PopulateFormatList(_In_ WDFDEVICE Device,
                                              _In_ WDFOBJECT FormatParent,
                                              _In_ ACXDATAFORMATLIST FormatList) {
    ACXDATAFORMAT defaultFmt = NULL;
    for (ULONG i = 0; i < ARRAYSIZE(g_AppleSupportedFormats); ++i) {
        KSDATAFORMAT_WAVEFORMATEXTENSIBLE wfex;
        AppleAudio_InitWaveFormatExt(&wfex,
                                     g_AppleSupportedFormats[i].SampleRate,
                                     g_AppleSupportedFormats[i].Channels,
                                     g_AppleSupportedFormats[i].ContainerBits,
                                     g_AppleSupportedFormats[i].ValidBits,
                                     g_AppleSupportedFormats[i].IsFloat);

        ACX_DATAFORMAT_CONFIG fmtCfg;
        ACX_DATAFORMAT_CONFIG_INIT_KS(&fmtCfg, &wfex);

        WDF_OBJECT_ATTRIBUTES attrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
        attrs.ParentObject = FormatParent;

        ACXDATAFORMAT fmt = NULL;
        NTSTATUS status = AcxDataFormatCreate(Device, &attrs, &fmtCfg, &fmt);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        status = AcxDataFormatListAddDataFormat(FormatList, fmt);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        if (i == 0U) {
            defaultFmt = fmt;
        }
    }

    if (defaultFmt != NULL) {
        NTSTATUS status = AcxDataFormatListAssignDefaultDataFormat(FormatList, defaultFmt);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_AssignSupportedFormats(_In_ WDFDEVICE Device,
                                                  _In_ ACXCIRCUIT Circuit,
                                                  _In_ ACXPIN HostPin) {
    /* 1. Populate built-in RAW mode format list (always present on ACX streaming pins) */
    ACXDATAFORMATLIST rawList = AcxPinGetRawDataFormatList(HostPin);
    if (rawList == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = AppleAudio_PopulateFormatList(Device, Circuit, rawList);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 2. Best-effort: create and assign a distinct DEFAULT signal-processing mode format
     * list for Windows AudioSrv using fresh ACXDATAFORMAT handles (never shared with rawList).
     * Non-fatal if ACX rejects DEFAULT mode on a raw-only circuit so EvtDeviceAdd never fails. */
    WDF_OBJECT_ATTRIBUTES dflAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&dflAttrs);
    dflAttrs.ParentObject = Circuit;

    ACX_DATAFORMAT_LIST_CONFIG dflCfg;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&dflCfg);

    ACXDATAFORMATLIST defaultList = NULL;
    NTSTATUS modeSt = AcxDataFormatListCreate(Device, &dflAttrs, &dflCfg, &defaultList);
    if (NT_SUCCESS(modeSt) && defaultList != NULL) {
        modeSt = AppleAudio_PopulateFormatList(Device, defaultList, defaultList);
        if (NT_SUCCESS(modeSt)) {
            modeSt = AcxPinAssignModeDataFormatList(
                HostPin, &AUDIO_SIGNALPROCESSINGMODE_DEFAULT, defaultList);
        }
        if (!NT_SUCCESS(modeSt)) {
            WdfObjectDelete(defaultList);
        }
    }

    /* 3. Best-effort: register COMMUNICATIONS signal-processing mode for Discord / VoIP /
     * in-game voice chat endpoints using fresh ACXDATAFORMAT handles (non-fatal). */
    WDF_OBJECT_ATTRIBUTES commAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&commAttrs);
    commAttrs.ParentObject = Circuit;

    ACX_DATAFORMAT_LIST_CONFIG commCfg;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&commCfg);

    ACXDATAFORMATLIST commList = NULL;
    NTSTATUS commSt = AcxDataFormatListCreate(Device, &commAttrs, &commCfg, &commList);
    if (NT_SUCCESS(commSt) && commList != NULL) {
        commSt = AppleAudio_PopulateFormatList(Device, commList, commList);
        if (NT_SUCCESS(commSt)) {
            commSt = AcxPinAssignModeDataFormatList(
                HostPin, &AUDIO_SIGNALPROCESSINGMODE_COMMUNICATIONS, commList);
        }
        if (!NT_SUCCESS(commSt)) {
            WdfObjectDelete(commList);
        }
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * ACX Render & Capture Circuit Creation
 * ========================================================================== */

static NTSTATUS AppleAudio_CreateVolumeAndMuteElements(_In_ WDFDEVICE Device,
                                                       _In_ ACXCIRCUIT Circuit,
                                                       _In_ BOOLEAN IsRender,
                                                       _In_ BOOLEAN IsHeadphone,
                                                       _In_ BOOLEAN IsHdmi,
                                                       _Out_ ACXMUTE *MuteOut,
                                                       _Out_ ACXVOLUME *VolumeOut) {
    ACXELEMENT elements[2] = { NULL, NULL };
    WDF_OBJECT_ATTRIBUTES attrs;

    /* 1. Volume element first in signal-flow order: SinkPin -> Volume -> Mute -> SourcePin */
    ACX_VOLUME_CALLBACKS volCbs;
    ACX_VOLUME_CALLBACKS_INIT(&volCbs);
    volCbs.EvtAcxVolumeAssignLevel   = AppleAudio_EvtVolumeAssignLevel;
    volCbs.EvtAcxVolumeRetrieveLevel = AppleAudio_EvtVolumeRetrieveLevel;

    ACX_VOLUME_CONFIG volCfg;
    ACX_VOLUME_CONFIG_INIT(&volCfg);
    volCfg.ChannelsCount = APPLE_AUDIO_MAX_VOL_CHANNELS;
    volCfg.Minimum       = IsRender ? APPLE_AUDIO_RENDER_VOL_MIN : APPLE_AUDIO_CAPTURE_VOL_MIN;
    volCfg.Maximum       = IsRender ? APPLE_AUDIO_RENDER_VOL_MAX : APPLE_AUDIO_CAPTURE_VOL_MAX;
    volCfg.SteppingDelta = APPLE_AUDIO_VOL_STEP;
    volCfg.Name          = &KSAUDFNAME_VOLUME_CONTROL;
    volCfg.Callbacks     = &volCbs;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_ELEMENT_CONTEXT);
    attrs.ParentObject = Circuit;

    NTSTATUS status = AcxVolumeCreate(Circuit, &attrs, &volCfg, (ACXVOLUME *)&elements[0]);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    PAPPLE_ELEMENT_CONTEXT volCtx = AppleAudioGetElementContext(elements[0]);
    volCtx->Device      = Device;
    volCtx->IsRender    = IsRender;
    volCtx->IsHeadphone = IsHeadphone;
    volCtx->IsHdmi      = IsHdmi;

    /* 2. Mute element */
    ACX_MUTE_CALLBACKS muteCbs;
    ACX_MUTE_CALLBACKS_INIT(&muteCbs);
    muteCbs.EvtAcxMuteAssignState   = AppleAudio_EvtMuteAssignState;
    muteCbs.EvtAcxMuteRetrieveState = AppleAudio_EvtMuteRetrieveState;

    ACX_MUTE_CONFIG muteCfg;
    ACX_MUTE_CONFIG_INIT(&muteCfg);
    muteCfg.ChannelsCount = APPLE_AUDIO_MAX_VOL_CHANNELS;
    muteCfg.Name          = IsRender ? &KSAUDFNAME_WAVE_MUTE : &KSAUDFNAME_MIC_MUTE;
    muteCfg.Callbacks     = &muteCbs;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_ELEMENT_CONTEXT);
    attrs.ParentObject = Circuit;

    status = AcxMuteCreate(Circuit, &attrs, &muteCfg, (ACXMUTE *)&elements[1]);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    PAPPLE_ELEMENT_CONTEXT muteCtx = AppleAudioGetElementContext(elements[1]);
    muteCtx->Device      = Device;
    muteCtx->IsRender    = IsRender;
    muteCtx->IsHeadphone = IsHeadphone;
    muteCtx->IsHdmi      = IsHdmi;

    status = AcxCircuitAddElements(Circuit, elements, ARRAYSIZE(elements));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    *VolumeOut = (ACXVOLUME)elements[0];
    *MuteOut   = (ACXMUTE)elements[1];
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAudio_CreateJackObject(_In_ WDFDEVICE Device,
                                            _In_ ACXPIN BridgePin,
                                            _In_ ULONG JackKind,
                                            _In_ ULONG ChannelMapping,
                                            _In_ ACX_JACK_CONNECTION_TYPE ConnType,
                                            _In_ ACX_JACK_GEO_LOCATION GeoLoc,
                                            _In_ ACX_JACK_GEN_LOCATION GenLoc,
                                            _In_ ACX_JACK_PORT_CONNECTION PortConn,
                                            _Out_ ACXJACK *JackOut) {
    ACX_JACK_CALLBACKS jackCbs;
    ACX_JACK_CALLBACKS_INIT(&jackCbs);
    jackCbs.EvtAcxJackRetrievePresenceState = AppleAudio_EvtJackRetrievePresence;

    ACX_JACK_CONFIG jackCfg;
    ACX_JACK_CONFIG_INIT(&jackCfg);
    jackCfg.Flags                      = AcxJackConfigJackDetection;
    jackCfg.Description.ChannelMapping = ChannelMapping;
    jackCfg.Description.Color          = 0x00000000U;
    jackCfg.Description.ConnectionType = ConnType;
    jackCfg.Description.GeoLocation    = GeoLoc;
    jackCfg.Description.GenLocation    = GenLoc;
    jackCfg.Description.PortConnection = PortConn;
    jackCfg.Callbacks                  = &jackCbs;

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_JACK_CONTEXT);
    attrs.ParentObject = BridgePin;

    ACXJACK jack = NULL;
    NTSTATUS status = AcxJackCreate(BridgePin, &attrs, &jackCfg, &jack);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    PAPPLE_JACK_CONTEXT jCtx = AppleAudioGetJackContext(jack);
    jCtx->Device   = Device;
    jCtx->JackKind = JackKind;

    *JackOut = jack;
    return STATUS_SUCCESS;
}

NTSTATUS AppleAudio_CreateRenderCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut) {
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(Device);
    if (!init) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AcxCircuitInitSetComponentId(init, &APPLE_RENDER_CIRCUIT_GUID);
    NTSTATUS status = AcxCircuitInitAssignName(init, &g_RenderCircuitName);
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        return status;
    }
    /* NOTE: ComponentId and ComponentUri are mutually exclusive in ACX (Acx01000.sys);
     * calling both returns STATUS_INVALID_PARAMETER (0xC000000D) from AcxCircuitCreate!
     * ALSO DO NOT call AcxCircuitInitAssignCategories(): Acx01000.sys requires
     * Categories[0] == {2c6bb644-e1ae-47f8-9a2b-1d1fa750f2fa} during AcxDeviceAddCircuit
     * (failing with STATUS_INVALID_DEVICE_STATE 0xC0000184 if overridden without it!), and
     * automatically populates {2c6bb644-..., AUDIO, RENDER, CAPTURE, REALTIME, TOPOLOGY}. */
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    AcxCircuitInitAssignAcxCreateStreamCallback(init, AppleAudio_EvtCircuitCreateStream);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_CIRCUIT_CONTEXT);

    ACXCIRCUIT circuit = NULL;
    status = AcxCircuitCreate(Device, &attrs, &init, &circuit);
    if (!NT_SUCCESS(status)) {
        if (init) {
            AcxCircuitInitFree(init);
        }
        return status;
    }

    PAPPLE_CIRCUIT_CONTEXT cCtx = AppleAudioGetCircuitContext(circuit);
    cCtx->Device      = Device;
    cCtx->IsRender    = TRUE;
    cCtx->IsHeadphone = FALSE;
    cCtx->IsHdmi      = FALSE;

    /* Create Host Streaming Sink Pin + Bridge Speaker Pin FIRST */
    ACXPIN pins[2] = { NULL, NULL };
    WDF_OBJECT_ATTRIBUTES pinAttrs;
    ACX_PIN_CONFIG pinCfg;

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category      = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams    = 1U;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category      = &KSNODETYPE_SPEAKER;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Attach single stereo jack object to Speaker bridge pin (avoids duplicate ChannelMapping
     * or duplicate AcxJackPropertiesIdDefault on a single bridge pin). */
    ACXJACK speakerJack = NULL;
    status = AppleAudio_CreateJackObject(
        Device, pins[1], APPLE_JACK_KIND_SPEAKER,
        SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT,
        AcxConnTypeAtapiInternal, AcxGeoLocFront, AcxGenLocPrimaryBox,
        AcxPortConnIntegratedDevice, &speakerJack);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxPinAddJacks(pins[1], &speakerJack, 1);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxCircuitAddPins(circuit, pins, ARRAYSIZE(pins));
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Add Render Volume & Mute ACX elements in signal-flow order (Host -> Volume -> Mute -> Speaker) */
    status = AppleAudio_CreateVolumeAndMuteElements(
        Device, circuit, TRUE, FALSE, FALSE, &cCtx->MuteElement, &cCtx->VolumeElement);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Assign real 48 kHz 16/24/32-bit PCM & 32-bit float stereo/mono ACXDATAFORMATLIST */
    status = AppleAudio_AssignSupportedFormats(Device, circuit, pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);
    devCtx->SpeakerJack = speakerJack;

    *CircuitOut = circuit;
    return STATUS_SUCCESS;
}

NTSTATUS AppleAudio_CreateHeadphoneCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut) {
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(Device);
    if (!init) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AcxCircuitInitSetComponentId(init, &APPLE_HEADPHONE_CIRCUIT_GUID);
    NTSTATUS status = AcxCircuitInitAssignName(init, &g_HeadphoneCircuitName);
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        return status;
    }
    /* NOTE: ComponentId and ComponentUri are mutually exclusive in ACX (0xC000000D).
     * Do NOT call AcxCircuitInitAssignCategories() — Acx01000.sys auto-populates
     * {2c6bb644-..., AUDIO, RENDER, CAPTURE, REALTIME, TOPOLOGY} and rejects overrides
     * lacking the internal {2c6bb644-...} GUID at index 0 with 0xC0000184! */
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    AcxCircuitInitAssignAcxCreateStreamCallback(init, AppleAudio_EvtCircuitCreateStream);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_CIRCUIT_CONTEXT);

    ACXCIRCUIT circuit = NULL;
    status = AcxCircuitCreate(Device, &attrs, &init, &circuit);
    if (!NT_SUCCESS(status)) {
        if (init) {
            AcxCircuitInitFree(init);
        }
        return status;
    }

    PAPPLE_CIRCUIT_CONTEXT cCtx = AppleAudioGetCircuitContext(circuit);
    cCtx->Device      = Device;
    cCtx->IsRender    = TRUE;
    cCtx->IsHeadphone = TRUE;
    cCtx->IsHdmi      = FALSE;

    /* Create Host Streaming Sink Pin + Bridge Headphone Pin (KSNODETYPE_HEADPHONES) FIRST */
    ACXPIN pins[2] = { NULL, NULL };
    WDF_OBJECT_ATTRIBUTES pinAttrs;
    ACX_PIN_CONFIG pinCfg;

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category      = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams    = 1U;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category      = &KSNODETYPE_HEADPHONES;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Dedicated 3.5mm CS42L84 headphone jack object with real dynamic jack detection */
    ACXJACK headphoneJack = NULL;
    status = AppleAudio_CreateJackObject(
        Device, pins[1], APPLE_JACK_KIND_HEADPHONE,
        SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT,
        AcxConnType3Point5mm, AcxGeoLocRight, AcxGenLocPrimaryBox,
        AcxPortConnJack, &headphoneJack);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxPinAddJacks(pins[1], &headphoneJack, 1);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxCircuitAddPins(circuit, pins, ARRAYSIZE(pins));
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Add dedicated 3.5mm Headphone Volume & Mute ACX elements (Host -> Volume -> Mute -> HP) */
    status = AppleAudio_CreateVolumeAndMuteElements(
        Device, circuit, TRUE, TRUE, FALSE, &cCtx->MuteElement, &cCtx->VolumeElement);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AppleAudio_AssignSupportedFormats(Device, circuit, pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);
    devCtx->HeadphoneJack = headphoneJack;

    *CircuitOut = circuit;
    return STATUS_SUCCESS;
}

NTSTATUS AppleAudio_CreateCaptureCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut) {
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(Device);
    if (!init) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AcxCircuitInitSetComponentId(init, &APPLE_CAPTURE_CIRCUIT_GUID);
    NTSTATUS status = AcxCircuitInitAssignName(init, &g_CaptureCircuitName);
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        return status;
    }
    /* NOTE: ComponentId and ComponentUri are mutually exclusive in ACX (0xC000000D).
     * Do NOT call AcxCircuitInitAssignCategories() — Acx01000.sys auto-populates
     * {2c6bb644-..., AUDIO, CAPTURE, REALTIME, TOPOLOGY} and rejects overrides
     * lacking the internal {2c6bb644-...} GUID at index 0 with 0xC0000184! */
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeCapture);
    AcxCircuitInitAssignAcxCreateStreamCallback(init, AppleAudio_EvtCircuitCreateStream);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_CIRCUIT_CONTEXT);

    ACXCIRCUIT circuit = NULL;
    status = AcxCircuitCreate(Device, &attrs, &init, &circuit);
    if (!NT_SUCCESS(status)) {
        if (init) {
            AcxCircuitInitFree(init);
        }
        return status;
    }

    PAPPLE_CIRCUIT_CONTEXT cCtx = AppleAudioGetCircuitContext(circuit);
    cCtx->Device      = Device;
    cCtx->IsRender    = FALSE;
    cCtx->IsHeadphone = FALSE;
    cCtx->IsHdmi      = FALSE;

    ACXPIN pins[2] = { NULL, NULL };
    WDF_OBJECT_ATTRIBUTES pinAttrs;
    ACX_PIN_CONFIG pinCfg;

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category      = &KSNODETYPE_MICROPHONE;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Attach integrated 3-mic array / TRRS headset microphone jack object.
     * Per ACX_JACK_DESCRIPTION contract, ChannelMapping MUST be 0 for capture pins! */
    ACXJACK micJack = NULL;
    status = AppleAudio_CreateJackObject(
        Device, pins[0], APPLE_JACK_KIND_MIC,
        0U,
        AcxConnTypeAtapiInternal, AcxGeoLocFront, AcxGenLocPrimaryBox,
        AcxPortConnIntegratedDevice, &micJack);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }
    status = AcxPinAddJacks(pins[0], &micJack, 1);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Create Capture Host Streaming Source Pin */
    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category      = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams    = 1U;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxCircuitAddPins(circuit, pins, ARRAYSIZE(pins));
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    /* Add Capture Volume & Mute ACX elements (Mic -> Volume -> Mute -> Host) */
    status = AppleAudio_CreateVolumeAndMuteElements(
        Device, circuit, FALSE, FALSE, FALSE, &cCtx->MuteElement, &cCtx->VolumeElement);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AppleAudio_AssignSupportedFormats(Device, circuit, pins[1]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);
    devCtx->MicJack = micJack;

    *CircuitOut = circuit;
    return STATUS_SUCCESS;
}

VOID AppleAudio_UpdateHdmiAudioPresence(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                        _In_ ULONG PortIndex,
                                        _In_ BOOLEAN Connected,
                                        _In_reads_opt_(EldLen) const UCHAR *Eld,
                                        _In_ ULONG EldLen) {
    if (DevCtx == NULL) {
        return;
    }
    bool changed = false;
    if (apple_hdmi_audio_update_eld(&DevCtx->HdmiAudio,
                                    PortIndex,
                                    Connected ? true : false,
                                    (const uint8_t *)Eld,
                                    EldLen,
                                    &changed) == APPLE_AUD_OK &&
        changed &&
        DevCtx->HdmiJack != NULL) {
        AcxJackChangeStateNotification(DevCtx->HdmiJack);
    }
}

NTSTATUS AppleAudio_CreateHdmiCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut) {
    PACXCIRCUIT_INIT init = AcxCircuitInitAllocate(Device);
    if (!init) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AcxCircuitInitSetComponentId(init, &APPLE_HDMI_CIRCUIT_GUID);
    NTSTATUS status = AcxCircuitInitAssignName(init, &g_HdmiCircuitName);
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        return status;
    }
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    AcxCircuitInitAssignAcxCreateStreamCallback(init, AppleAudio_EvtCircuitCreateStream);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_CIRCUIT_CONTEXT);

    ACXCIRCUIT circuit = NULL;
    status = AcxCircuitCreate(Device, &attrs, &init, &circuit);
    if (!NT_SUCCESS(status)) {
        if (init) {
            AcxCircuitInitFree(init);
        }
        return status;
    }

    PAPPLE_CIRCUIT_CONTEXT cCtx = AppleAudioGetCircuitContext(circuit);
    cCtx->Device      = Device;
    cCtx->IsRender    = TRUE;
    cCtx->IsHeadphone = FALSE;
    cCtx->IsHdmi      = TRUE;

    ACXPIN pins[2] = { NULL, NULL };
    WDF_OBJECT_ATTRIBUTES pinAttrs;
    ACX_PIN_CONFIG pinCfg;

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category      = &KSCATEGORY_AUDIO;
    pinCfg.MaxStreams    = 1U;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&pinAttrs);
    pinAttrs.ParentObject = circuit;

    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type          = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category      = &KSNODETYPE_HDMI_INTERFACE;
    status = AcxPinCreate(circuit, &pinAttrs, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    ACXJACK hdmiJack = NULL;
    status = AppleAudio_CreateJackObject(
        Device, pins[1], APPLE_JACK_KIND_HDMI_DP,
        SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT,
        AcxConnTypeOtherDigital, AcxGeoLocHDMI, AcxGenLocPrimaryBox,
        AcxPortConnJack, &hdmiJack);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxPinAddJacks(pins[1], &hdmiJack, 1);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AcxCircuitAddPins(circuit, pins, ARRAYSIZE(pins));
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AppleAudio_CreateVolumeAndMuteElements(
        Device, circuit, TRUE, FALSE, TRUE, &cCtx->MuteElement, &cCtx->VolumeElement);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    status = AppleAudio_AssignSupportedFormats(Device, circuit, pins[0]);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(circuit);
        return status;
    }

    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);
    devCtx->HdmiJack = hdmiJack;

    *CircuitOut = circuit;
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * ADMAC Interrupts (admac-sio IRQ 760 + admac-aop-audio IRQ 359) & Safety Timer
 * ========================================================================== */

BOOLEAN AppleAudio_EvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID) {
    UNREFERENCED_PARAMETER(MessageID);
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);

    if (!devCtx->HardwareReady || (devCtx->El2AopAudioMode && !devCtx->AopBasePowered)) {
        return FALSE;
    }

    uint32_t txMask = 0U, rxMask = 0U;
    (void)apple_admac_handle_irq(&devCtx->Admac, &txMask, &rxMask);
    if (txMask != 0U || rxMask != 0U) {
        LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
        if (txMask != 0U) {
            if ((txMask & (1U << APPLE_T8112_ADMAC_SPK_TX_CH)) != 0U) {
                (void)InterlockedIncrement(&devCtx->TotalAdmacTx0Irqs);
            }
            InterlockedExchange64(&devCtx->LastTxIrqQpc, qpc.QuadPart);
            InterlockedOr(&devCtx->PendingTxIrqMask, (LONG)txMask);
        }
        if (rxMask != 0U) {
            InterlockedExchange64(&devCtx->LastRxIrqQpc, qpc.QuadPart);
            InterlockedOr(&devCtx->PendingRxIrqMask, (LONG)rxMask);
        }
        WdfInterruptQueueDpcForIsr(Interrupt);
        return TRUE;
    }
    return FALSE;
}

/* Advance monotonic packet completion state for an active stream from actual
 * hardware ADMAC progress. Caller MUST hold DevCtx->HardwareLock!
 * When ExactPeriodMatch == TRUE, uses exact DESC_DONE chan->total_bytes_completed
 * boundaries (eliminating 2048-byte SRAM pre-fetch jitter).
 * Returns a referenced ACXSTREAM in *StreamOut and a contiguous range
 * [*FirstCompletedPacketOut .. +*CompletedCountOut-1] (capped <= 8) so the DPC
 * never coalesces/drops intermediate WaveRT packet notifications! */
static VOID AppleAudio_AdvanceStreamOnDpcLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                                _In_ PAPPLE_STREAM_CONTEXT StreamCtx,
                                                _Out_ ACXSTREAM *StreamOut,
                                                _Out_ ULONGLONG *FirstCompletedPacketOut,
                                                _Out_ ULONG *CompletedCountOut) {
    *StreamOut = NULL;
    *FirstCompletedPacketOut = 0ULL;
    *CompletedCountOut = 0U;

    if (StreamCtx == NULL || !StreamCtx->Running || StreamCtx->Stream == NULL ||
        StreamCtx->PacketDmaBytes == 0U || StreamCtx->AdmacChannel >= ADMAC_MAX_CHANNELS) {
        return;
    }

    ULONGLONG completedBytes = StreamCtx->RunStartBytes;
    if (StreamCtx->ExactPeriodMatch) {
        if (!StreamCtx->IsRender && StreamCtx->UseAopAdmac) {
            if (DevCtx->AopAdmacReady && DevCtx->AopMicPowered) {
                if (DevCtx->AopInterrupt != NULL) {
                    WdfInterruptAcquireLock(DevCtx->AopInterrupt);
                }
                const apple_admac_chan_t *chan = &DevCtx->AdmacAop.rx[StreamCtx->AdmacChannel];
                ULONGLONG admacCompleted =
                    (chan->total_bytes_completed >= StreamCtx->AdmacBytesAtRunStart)
                        ? (chan->total_bytes_completed - StreamCtx->AdmacBytesAtRunStart)
                        : 0ULL;
                completedBytes = StreamCtx->RunStartBytes + admacCompleted;
                if (DevCtx->AopInterrupt != NULL) {
                    WdfInterruptReleaseLock(DevCtx->AopInterrupt);
                }
            }
        } else {
            apple_admac_dir_t dir = StreamCtx->IsRender ? ADMAC_DIR_TX : ADMAC_DIR_RX;
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            const apple_admac_chan_t *chan =
                (dir == ADMAC_DIR_TX) ? &DevCtx->Admac.tx[StreamCtx->AdmacChannel]
                                      : &DevCtx->Admac.rx[StreamCtx->AdmacChannel];
            ULONGLONG admacCompleted =
                (chan->total_bytes_completed >= StreamCtx->AdmacBytesAtRunStart)
                    ? (chan->total_bytes_completed - StreamCtx->AdmacBytesAtRunStart)
                    : 0ULL;
            completedBytes = StreamCtx->RunStartBytes + admacCompleted;
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
        }
        if (completedBytes > StreamCtx->LastReportedTotalBytes) {
            StreamCtx->LastReportedTotalBytes = completedBytes;
        }
    } else {
        completedBytes = AppleAudio_QueryStreamTotalBytesLocked(DevCtx, StreamCtx);
    }

    ULONGLONG dmaFrameBytes =
        (ULONGLONG)((StreamCtx->DmaChannels > 0U) ? StreamCtx->DmaChannels : 2U) * 4ULL;
    ULONGLONG hwCompletedPkts = completedBytes / (ULONGLONG)StreamCtx->PacketDmaBytes;

    if (hwCompletedPkts > StreamCtx->CompletedPacketCount) {
        ULONGLONG firstPkt = StreamCtx->CompletedPacketCount;
        ULONGLONG delta = hwCompletedPkts - StreamCtx->CompletedPacketCount;
        ULONG notifyCount = (delta > 8ULL) ? 8U : (ULONG)delta;
        if (delta > 8ULL) {
            firstPkt = hwCompletedPkts - 8ULL;
        }
        StreamCtx->CompletedPacketCount = hwCompletedPkts;
        StreamCtx->CurrentPacketIndex   = hwCompletedPkts;
        StreamCtx->FramesPresented      = (dmaFrameBytes > 0ULL) ? (completedBytes / dmaFrameBytes) : 0ULL;
        (void)InterlockedExchangeAdd(&StreamCtx->IrqCompletions, (LONG)notifyCount);
        *FirstCompletedPacketOut = firstPkt;
        *CompletedCountOut       = notifyCount;
        *StreamOut               = StreamCtx->Stream;
        WdfObjectReference(*StreamOut);
    }
}

/* Zero each just-completed render DMA period when Windows has NOT already written
 * the next ring lap's packet (`pktIdx + ringPkts`) into that slot. Eliminates
 * repeating-buffer "machine-gun buzzing" on game/system underruns.
 * Caller MUST hold DevCtx->HardwareLock! */
static BOOLEAN AppleAudio_ZeroCompletedRenderPeriodsLocked(_In_ PAPPLE_STREAM_CONTEXT StreamCtx,
                                                           _In_ ULONGLONG FirstPkt,
                                                           _In_ ULONG NotifyCount) {
    if (StreamCtx == NULL || !StreamCtx->IsRender || StreamCtx->IsHdmi ||
        StreamCtx->DmaVa == NULL || StreamCtx->DmaBufferBytes == 0U ||
        StreamCtx->PacketDmaBytes == 0U ||
        StreamCtx->PacketDmaBytes > StreamCtx->DmaBufferBytes ||
        NotifyCount == 0U) {
        return FALSE;
    }
    ULONG ringPkts = (StreamCtx->ExactPeriodMatch && StreamCtx->DmaPeriodCount > 0U)
                         ? StreamCtx->DmaPeriodCount
                         : (StreamCtx->DmaBufferBytes / StreamCtx->PacketDmaBytes);
    if (ringPkts == 0U) {
        return FALSE;
    }

    BOOLEAN didZero = FALSE;
    for (ULONG i = 0U; i < NotifyCount; ++i) {
        ULONGLONG pktIdx = FirstPkt + (ULONGLONG)i;
        if (!StreamCtx->HasSubmittedRenderPacket ||
            StreamCtx->LastSubmittedRenderPacket < (pktIdx + (ULONGLONG)ringPkts)) {
            ULONGLONG relPkt = (pktIdx >= StreamCtx->RunStartPacket)
                                   ? (pktIdx - StreamCtx->RunStartPacket)
                                   : 0ULL;
            ULONG dmaOff = (ULONG)((relPkt * (ULONGLONG)StreamCtx->PacketDmaBytes) %
                                   (ULONGLONG)StreamCtx->DmaBufferBytes);
            AppleAudio_ZeroUncachedDmaRingNoFence(
                StreamCtx->DmaVa,
                StreamCtx->DmaBufferBytes,
                dmaOff,
                StreamCtx->PacketDmaBytes);
            didZero = TRUE;
        }
    }
    return didZero;
}

/* Compute strictly monotonic per-packet completion and start QPC timestamps for
 * coalesced DPC completions (0 FPU). Caller MUST hold DevCtx->HardwareLock! */
static VOID AppleAudio_ComputePacketQpcsLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                               _Inout_ PAPPLE_STREAM_CONTEXT StreamCtx,
                                               _In_ ULONGLONG IrqQpc,
                                               _In_ ULONG NotifyCount,
                                               _Out_writes_(8) ULONGLONG *EndQpcsOut,
                                               _Out_writes_(8) ULONGLONG *StartQpcsOut) {
    ULONGLONG pktTicks = 0ULL;
    if (DevCtx->QpcFreq > 0ULL && StreamCtx->SampleRateHz > 0U && StreamCtx->HostBlockAlign > 0U) {
        ULONGLONG framesPerPkt = (ULONGLONG)(StreamCtx->HostPacketBytes / StreamCtx->HostBlockAlign);
        pktTicks = (framesPerPkt * DevCtx->QpcFreq) / (ULONGLONG)StreamCtx->SampleRateHz;
    }
    if (pktTicks == 0ULL) {
        pktTicks = 1ULL;
    }
    ULONGLONG span = (NotifyCount > 1U) ? ((ULONGLONG)(NotifyCount - 1U) * pktTicks) : 0ULL;
    ULONGLONG firstEnd = (IrqQpc > span) ? (IrqQpc - span) : IrqQpc;
    if (StreamCtx->LastNotifiedQpc != 0ULL && firstEnd <= StreamCtx->LastNotifiedQpc) {
        firstEnd = StreamCtx->LastNotifiedQpc + 1ULL;
    }
    for (ULONG i = 0U; i < NotifyCount && i < 8U; ++i) {
        ULONGLONG endQpc = firstEnd + ((ULONGLONG)i * pktTicks);
        if (StreamCtx->LastNotifiedQpc != 0ULL && endQpc <= StreamCtx->LastNotifiedQpc) {
            endQpc = StreamCtx->LastNotifiedQpc + 1ULL;
        }
        EndQpcsOut[i]   = endQpc;
        StartQpcsOut[i] = (endQpc > pktTicks) ? (endQpc - pktTicks) : endQpc;
        StreamCtx->LastNotifiedQpc = endQpc;
    }
}

VOID AppleAudio_EvtInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject) {
    UNREFERENCED_PARAMETER(AssociatedObject);
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);

    ULONG txMask = (ULONG)InterlockedExchange(&devCtx->PendingTxIrqMask, 0);
    ULONG rxMask = (ULONG)InterlockedExchange(&devCtx->PendingRxIrqMask, 0);
    ULONGLONG txQpc = (ULONGLONG)InterlockedCompareExchange64(&devCtx->LastTxIrqQpc, 0, 0);
    ULONGLONG rxQpc = (ULONGLONG)InterlockedCompareExchange64(&devCtx->LastRxIrqQpc, 0, 0);
    if (txQpc == 0ULL || rxQpc == 0ULL) {
        ULONGLONG nowQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
        if (txQpc == 0ULL) txQpc = nowQpc;
        if (rxQpc == 0ULL) rxQpc = nowQpc;
    }

    ACXSTREAM renderStream = NULL;
    ULONGLONG renderFirstPkt = 0ULL;
    ULONG     renderNotifyCount = 0U;
    ULONGLONG renderEndQpcs[8] = { 0ULL };
    ULONGLONG renderStartQpcs[8] = { 0ULL };
    ACXSTREAM hpStream = NULL;
    ULONGLONG hpFirstPkt = 0ULL;
    ULONG     hpNotifyCount = 0U;
    ULONGLONG hpEndQpcs[8] = { 0ULL };
    ULONGLONG hpStartQpcs[8] = { 0ULL };
    ACXSTREAM captureStream = NULL;
    ULONGLONG captureFirstPkt = 0ULL;
    ULONG     captureNotifyCount = 0U;
    ULONGLONG captureEndQpcs[8] = { 0ULL };
    ULONGLONG captureStartQpcs[8] = { 0ULL };
    BOOLEAN   didZeroDma = FALSE;

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    if (txMask != 0U && devCtx->ActiveRenderStream != NULL) {
        PAPPLE_STREAM_CONTEXT sCtx = devCtx->ActiveRenderStream;
        if (sCtx->AdmacChannel < ADMAC_MAX_CHANNELS &&
            (txMask & (1U << sCtx->AdmacChannel)) != 0U) {
            AppleAudio_AdvanceStreamOnDpcLocked(
                devCtx, sCtx, &renderStream, &renderFirstPkt, &renderNotifyCount);
            if (renderStream != NULL && renderNotifyCount > 0U) {
                if (AppleAudio_ZeroCompletedRenderPeriodsLocked(
                        sCtx, renderFirstPkt, renderNotifyCount)) {
                    didZeroDma = TRUE;
                }
                AppleAudio_ComputePacketQpcsLocked(
                    devCtx, sCtx, txQpc, renderNotifyCount, renderEndQpcs, renderStartQpcs);
            }
        }
    }
    if (txMask != 0U && devCtx->ActiveHeadphoneStream != NULL) {
        PAPPLE_STREAM_CONTEXT sCtx = devCtx->ActiveHeadphoneStream;
        if (sCtx->AdmacChannel < ADMAC_MAX_CHANNELS &&
            (txMask & (1U << sCtx->AdmacChannel)) != 0U) {
            AppleAudio_AdvanceStreamOnDpcLocked(
                devCtx, sCtx, &hpStream, &hpFirstPkt, &hpNotifyCount);
            if (hpStream != NULL && hpNotifyCount > 0U) {
                if (AppleAudio_ZeroCompletedRenderPeriodsLocked(
                        sCtx, hpFirstPkt, hpNotifyCount)) {
                    didZeroDma = TRUE;
                }
                AppleAudio_ComputePacketQpcsLocked(
                    devCtx, sCtx, txQpc, hpNotifyCount, hpEndQpcs, hpStartQpcs);
            }
        }
    }
    if (rxMask != 0U && devCtx->ActiveCaptureStream != NULL) {
        PAPPLE_STREAM_CONTEXT sCtx = devCtx->ActiveCaptureStream;
        if (!sCtx->UseAopAdmac &&
            sCtx->AdmacChannel < ADMAC_MAX_CHANNELS &&
            (rxMask & (1U << sCtx->AdmacChannel)) != 0U) {
            AppleAudio_AdvanceStreamOnDpcLocked(
                devCtx, sCtx, &captureStream, &captureFirstPkt, &captureNotifyCount);
            if (captureStream != NULL && captureNotifyCount > 0U) {
                AppleAudio_ComputePacketQpcsLocked(
                    devCtx, sCtx, rxQpc, captureNotifyCount, captureEndQpcs, captureStartQpcs);
            }
        }
    }
    if (didZeroDma) {
        /* Drain non-coherent write-combined silence stores to DRAM BEFORE releasing lock / notifying ACX */
        AppleAudio_DmaFullBarrier();
    }
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    /* Signal Windows ACX RT packet completion for EVERY completed packet outside HardwareLock */
    if (renderStream != NULL) {
        for (ULONG i = 0U; i < renderNotifyCount; ++i) {
            (void)AcxRtStreamNotifyPacketComplete(
                renderStream, renderFirstPkt + (ULONGLONG)i, renderEndQpcs[i]);
        }
        (void)InterlockedExchangeAdd(&devCtx->TotalDpcPacketsNotified, (LONG)renderNotifyCount);
        WdfObjectDereference(renderStream);
    }
    if (hpStream != NULL) {
        for (ULONG i = 0U; i < hpNotifyCount; ++i) {
            (void)AcxRtStreamNotifyPacketComplete(
                hpStream, hpFirstPkt + (ULONGLONG)i, hpEndQpcs[i]);
        }
        (void)InterlockedExchangeAdd(&devCtx->TotalDpcPacketsNotified, (LONG)hpNotifyCount);
        WdfObjectDereference(hpStream);
    }
    if (captureStream != NULL) {
        PAPPLE_STREAM_CONTEXT capCtx = AppleAudioGetStreamContext(captureStream);
        for (ULONG i = 0U; i < captureNotifyCount; ++i) {
            ULONGLONG pktIdx = captureFirstPkt + (ULONGLONG)i;
            (void)AppleAudio_MaterializeCapturePacket(devCtx, capCtx, pktIdx, captureStartQpcs[i]);
            (void)AcxRtStreamNotifyPacketComplete(captureStream, pktIdx, captureEndQpcs[i]);
        }
        (void)InterlockedExchangeAdd(&devCtx->TotalCaptureDpcNotified, (LONG)captureNotifyCount);
        WdfObjectDereference(captureStream);
    }
}

BOOLEAN AppleAudio_EvtAopInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID) {
    UNREFERENCED_PARAMETER(MessageID);
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);

    if (!devCtx->HardwareReady || !devCtx->AopAdmacReady || !devCtx->AopMicPowered) {
        return FALSE;
    }

    uint32_t txMask = 0U, rxMask = 0U;
    (void)apple_admac_handle_irq(&devCtx->AdmacAop, &txMask, &rxMask);
    if (rxMask != 0U) {
        LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
        (void)InterlockedIncrement(&devCtx->TotalAopRxIrqs);
        InterlockedExchange64(&devCtx->LastAopRxIrqQpc, qpc.QuadPart);
        InterlockedOr(&devCtx->PendingAopRxIrqMask, (LONG)rxMask);
        WdfInterruptQueueDpcForIsr(Interrupt);
        return TRUE;
    }
    return FALSE;
}

VOID AppleAudio_EvtAopInterruptDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject) {
    UNREFERENCED_PARAMETER(AssociatedObject);
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);

    ULONG aopRxMask = (ULONG)InterlockedExchange(&devCtx->PendingAopRxIrqMask, 0);
    ULONGLONG aopQpc = (ULONGLONG)InterlockedCompareExchange64(&devCtx->LastAopRxIrqQpc, 0, 0);
    if (aopQpc == 0ULL) {
        aopQpc = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    }

    ACXSTREAM captureStream = NULL;
    ULONGLONG firstPkt = 0ULL;
    ULONG     notifyCount = 0U;
    ULONGLONG aopEndQpcs[8] = { 0ULL };
    ULONGLONG aopStartQpcs[8] = { 0ULL };

    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    if (aopRxMask != 0U && devCtx->ActiveCaptureStream != NULL) {
        PAPPLE_STREAM_CONTEXT sCtx = devCtx->ActiveCaptureStream;
        if (sCtx->UseAopAdmac &&
            sCtx->AdmacChannel < ADMAC_MAX_CHANNELS &&
            (aopRxMask & (1U << sCtx->AdmacChannel)) != 0U) {
            AppleAudio_AdvanceStreamOnDpcLocked(devCtx, sCtx, &captureStream, &firstPkt, &notifyCount);
            if (captureStream != NULL && notifyCount > 0U) {
                AppleAudio_ComputePacketQpcsLocked(
                    devCtx, sCtx, aopQpc, notifyCount, aopEndQpcs, aopStartQpcs);
            }
        }
    }
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);

    if (captureStream != NULL) {
        PAPPLE_STREAM_CONTEXT capCtx = AppleAudioGetStreamContext(captureStream);
        for (ULONG i = 0U; i < notifyCount; ++i) {
            ULONGLONG pktIdx = firstPkt + (ULONGLONG)i;
            (void)AppleAudio_MaterializeCapturePacket(devCtx, capCtx, pktIdx, aopStartQpcs[i]);
            (void)AcxRtStreamNotifyPacketComplete(captureStream, pktIdx, aopEndQpcs[i]);
        }
        (void)InterlockedExchangeAdd(&devCtx->TotalCaptureDpcNotified, (LONG)notifyCount);
        WdfObjectDereference(captureStream);
    }
}

VOID AppleAudio_EvtSafetyTimer(_In_ WDFTIMER Timer) {
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);
    if (!devCtx->HardwareReady ||
        InterlockedCompareExchange(&devCtx->WatchdogEnabled, 0, 0) == 0) {
        return;
    }

    /* Check whether speaker output (WaveRT render or WinPE diag) is currently active.
     * Adaptive polling runs at 200 ms (5 Hz) active thermal/fault supervision during
     * playback (4x lower I2C bus/CPU overhead) and 250 ms idle jack-sense! */
    BOOLEAN renderActive = FALSE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
    renderActive = (devCtx->ActiveRenderStream != NULL &&
                    devCtx->ActiveRenderStream->Running)
                       ? TRUE
                       : FALSE;
    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
    if (InterlockedCompareExchange(&devCtx->DiagActive, 0, 0) != 0) {
        renderActive = TRUE;
    }

    ULONG tickNum = ++devCtx->SafetyIdleTickCount;
    BOOLEAN pollJack = (!renderActive) || ((tickNum & 1U) == 0U);
    BOOLEAN jackChangedNow = FALSE;

    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);

    /* Determine thermal/fault urgency: throttle I2C amp telemetry polling to 1 Hz
     * whenever voice-coil & die temperatures are cool (< 60 C / < 65 C) with 0 trips
     * and 0 consecutive I2C errors; escalate to 5 Hz when warm, tripped, or recovering. */
    int32_t maxCoilTempMc = APPLE_DSP_AMBIENT_TEMP_MC;
    uint32_t dspTripFlags = SPEAKER_TRIP_NONE;
    if (devCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        dspTripFlags = apple_speaker_dsp_get_trip_flags(&devCtx->SpeakerDsp);
        for (uint32_t c = 0U; c < devCtx->SpeakerDsp.num_channels && c < APPLE_AUDIO_MAX_SPEAKERS; ++c) {
            if (devCtx->SpeakerDsp.ch[c].coil_temp_mc > maxCoilTempMc) {
                maxCoilTempMc = devCtx->SpeakerDsp.ch[c].coil_temp_mc;
            }
        }
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    }
    int32_t maxDieTempMc = APPLE_DSP_AMBIENT_TEMP_MC;
    ULONG ampCountSnap = AppleAudio_SpeakerAmpCount(devCtx);
    for (ULONG i = 0U; i < ampCountSnap && i < APPLE_AUDIO_MAX_SPEAKERS; ++i) {
        int32_t dt = (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L)
                         ? devCtx->Tas5770lAmps.amps[i].last_telemetry.die_temp_mc
                         : devCtx->SpeakerAmps.amps[i].last_telemetry.die_temp_mc;
        if (dt > maxDieTempMc) {
            maxDieTempMc = dt;
        }
    }
    BOOLEAN emergMuted = AppleAudio_SpeakerIsEmergencyMuted(devCtx);
    BOOLEAN isCoolHealthy = (maxCoilTempMc < 60000 &&
                             maxDieTempMc < 65000 &&
                             dspTripFlags == SPEAKER_TRIP_NONE &&
                             !emergMuted &&
                             devCtx->AmpPollConsecErrors == 0U)
                                ? TRUE
                                : FALSE;
    BOOLEAN pollAmps = isCoolHealthy
                           ? (renderActive ? ((tickNum % 5U) == 0U) : ((tickNum & 3U) == 0U))
                           : TRUE;

    /* 1. Poll Cirrus Logic CS42L84/CS42L83 jack detect (250 ms idle / 400 ms active) ->
     * switch Speakers/Headphones & DMIC/Headset Mic automatically. */
    if (pollJack &&
        devCtx->HeadphoneCodecReady &&
        InterlockedCompareExchange(&devCtx->DiagActive, 0, 0) == 0) {
        bool jackChanged = false;
        if (apple_cs42l84_poll_jack(&devCtx->HeadphoneCodec, &jackChanged) == APPLE_AUD_OK &&
            jackChanged) {
            jackChangedNow = TRUE;
            apple_audio_route_t targetOut =
                (devCtx->HeadphoneCodec.jack_state == CS42L84_JACK_NONE)
                    ? APPLE_ROUTE_SPEAKERS
                    : APPLE_ROUTE_HEADPHONE;
            apple_audio_capture_route_t targetCap = AppleAudio_ResolveCaptureRoute(
                devCtx,
                (devCtx->HeadphoneCodec.jack_state == CS42L84_JACK_HEADSET)
                    ? APPLE_AUD_CAP_HEADSET_MIC
                    : APPLE_AUD_CAP_DMIC);
            AppleAudio_SwitchOutputRouteLocked(devCtx, targetOut);
            AppleAudio_SwitchCaptureRouteLocked(devCtx, targetCap);
        }
    }

    /* 2. Poll all SN012776 / TAS5770L smart amps -> feed die temp & real safety faults into DSP.
     *    1 Hz when cool & healthy; 5 Hz when warm, tripped, or retrying I2C errors. */
    apple_aud_status_t pollSt = APPLE_AUD_OK;
    uint32_t faultAmpMask = 0U;
    if (pollAmps && devCtx->SpeakerAmpsReady) {
        uint8_t combinedFlags = 0U;
        pollSt = (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L)
                     ? apple_tas5770l_poll_all_faults(&devCtx->Tas5770lAmps, &faultAmpMask, &combinedFlags)
                     : apple_sn012776_poll_all_faults(&devCtx->SpeakerAmps, &faultAmpMask, &combinedFlags);
        if (pollSt != APPLE_AUD_OK) {
            /* Require >= 3 consecutive I2C errors before tripping bus-loss emergency mute
             * so a transient NACK / bus stretch never permanently silences gameplay! */
            if (devCtx->AmpPollConsecErrors < 100U) {
                devCtx->AmpPollConsecErrors++;
            }
            if (devCtx->AmpPollConsecErrors >= 3U &&
                devCtx->ActiveRoute == APPLE_ROUTE_SPEAKERS &&
                !AppleAudio_SpeakerIsEmergencyMuted(devCtx)) {
                KIRQL dspIrql;
                KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
                (void)apple_speaker_dsp_report_amp_status(
                    &devCtx->SpeakerDsp, 0U, APPLE_DSP_AMBIENT_TEMP_MC, SN012776_FAULT_BROWNOUT);
                KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            }
        } else {
            devCtx->AmpPollConsecErrors = 0U;
            if (faultAmpMask != 0U) {
                ULONG ampCount = AppleAudio_SpeakerAmpCount(devCtx);
                for (uint32_t i = 0; i < ampCount; ++i) {
                    if ((faultAmpMask & (1U << i)) != 0U) {
                        uint8_t ltch0 = 0U;
                        int32_t dieTempMc = APPLE_DSP_AMBIENT_TEMP_MC;
                        if (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
                            const apple_tas5770l_amp_t *tamp = &devCtx->Tas5770lAmps.amps[i];
                            ltch0 = tamp->last_telemetry.fault_latch0;
                            dieTempMc = tamp->last_telemetry.die_temp_mc;
                        } else {
                            const apple_sn012776_amp_t *samp = &devCtx->SpeakerAmps.amps[i];
                            ltch0 = samp->last_telemetry.fault_latch0;
                            dieTempMc = samp->last_telemetry.die_temp_mc;
                        }
                        /* SN012776_FAULT_CLIP is NOT a fatal hard-trip fault (transient limiter
                         * action is normal on loud gaming SFX); only real safety faults trip! */
                        uint8_t faultFlags = (uint8_t)(ltch0 & SN012776_FAULT_SAFETY_MASK);
                        if (dieTempMc >= SN012776_SAFE_DIE_TEMP_MAX_MC) {
                            faultFlags |= SN012776_FAULT_OVER_TEMP;
                        }
                        if (faultFlags != 0U) {
                            KIRQL dspIrql;
                            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
                            (void)apple_speaker_dsp_report_amp_status(
                                &devCtx->SpeakerDsp,
                                i,
                                dieTempMc,
                                faultFlags);
                            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
                        }
                    }
                }
            }
        }
    }

    /* 2b. Cooldown auto-recovery once modeled voice-coil cools below (soft_knee - 10 C)
     *     and hardware amp latches/die temp verify clear. Fail-closed arrays where
     *     SpeakerAmpsReady == FALSE are never recovered here. */
    if (devCtx->SpeakerDspReady && devCtx->SpeakerAmpsReady) {
        BOOLEAN curEmerg = AppleAudio_SpeakerIsEmergencyMuted(devCtx);
        uint32_t curTrip = SPEAKER_TRIP_NONE;
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
            curTrip = apple_speaker_dsp_get_trip_flags(&devCtx->SpeakerDsp);
            KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
        }
        if (curTrip != SPEAKER_TRIP_NONE || curEmerg) {
            ULONG tickMs = renderActive ? APPLE_AUDIO_SAFETY_POLL_ACTIVE_MS : APPLE_AUDIO_SAFETY_POLL_IDLE_MS;
            ULONG coolMs = (!renderActive || curEmerg) ? tickMs : 0U;
            BOOLEAN allCoilsCooled = TRUE;
            {
                KIRQL dspIrql;
                KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
                (void)apple_speaker_dsp_try_recover(&devCtx->SpeakerDsp, coolMs, false);
                for (uint32_t c = 0U; c < devCtx->SpeakerDsp.num_channels && c < APPLE_AUDIO_MAX_SPEAKERS; ++c) {
                    const apple_dsp_chan_t *ch = &devCtx->SpeakerDsp.ch[c];
                    if (ch->coil_temp_mc >= (ch->cfg.thermal_soft_start_mc - 10000)) {
                        allCoilsCooled = FALSE;
                        break;
                    }
                }
                KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
            }
            if (allCoilsCooled && pollAmps && pollSt == APPLE_AUD_OK && faultAmpMask == 0U) {
                BOOLEAN hwCleared = TRUE;
                if (curEmerg) {
                    hwCleared = (AppleAudio_SpeakerClearEmergencyMute(devCtx) == APPLE_AUD_OK)
                                    ? TRUE
                                    : FALSE;
                }
                if (hwCleared) {
                    bool dspCleared = false;
                    {
                        KIRQL dspIrql;
                        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
                        dspCleared = apple_speaker_dsp_try_recover(&devCtx->SpeakerDsp, 0U, true);
                        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
                    }
                    if (dspCleared &&
                        renderActive &&
                        devCtx->ActiveRoute == APPLE_ROUTE_SPEAKERS &&
                        InterlockedCompareExchange(&devCtx->DiagActive, 0, 0) == 0) {
                        AppleAudio_SyncSpeakerDspAndAmpsFromVolumeLocked(devCtx);
                    }
                }
            }
        }
    }

    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);

    /* 3. Publish passive-level telemetry ONLY on actual jack / CS42 state changes
     *    (eliminates periodic 1 Hz registry write overhead during active gameplay). */
    BOOLEAN cs42Dirty = (InterlockedExchange(&devCtx->Cs42DiagDirty, 0) != 0) ? TRUE : FALSE;
    if (jackChangedNow || cs42Dirty) {
        AppleAudio_PublishDiagTelemetry(devCtx);
    }

    if (devCtx->HardwareReady &&
        devCtx->SafetyWatchdogTimer != NULL &&
        InterlockedCompareExchange(&devCtx->WatchdogEnabled, 0, 0) != 0) {
        ULONG nextMs = renderActive ? APPLE_AUDIO_SAFETY_POLL_ACTIVE_MS : APPLE_AUDIO_SAFETY_POLL_IDLE_MS;
        WdfTimerStart(devCtx->SafetyWatchdogTimer, WDF_REL_TIMEOUT_IN_MS(nextMs));
    }
}

/* ==========================================================================
 * WinPE / Console Diagnostic Control Device & Buffered IOCTL Handlers
 *   - IOCTL_APPLE_AUDIO_DIAG_STATUS      (0xA01, FILE_READ_ACCESS)
 *   - IOCTL_APPLE_AUDIO_DIAG_TEST_TONE   (0xA02, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
 *   - IOCTL_APPLE_AUDIO_DIAG_CAPTURE_MIC (0xA03, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
 *
 * All IOCTLs run strictly at PASSIVE_LEVEL, zero FPU, zero libc, bounded polls.
 * ========================================================================== */

static PAPPLE_AUDIO_DEVICE_CONTEXT AppleAudio_AcquireDiagDevCtx(VOID) {
    KIRQL oldIrql;
    PAPPLE_AUDIO_DEVICE_CONTEXT ctx = NULL;
    KeAcquireSpinLock(&g_DiagLock, &oldIrql);
    if (g_DiagDevCtx != NULL && g_DiagRundownActive) {
        if (ExAcquireRundownProtection(&g_DiagRundown)) {
            ctx = g_DiagDevCtx;
        }
    }
    KeReleaseSpinLock(&g_DiagLock, oldIrql);
    return ctx;
}

static VOID AppleAudio_ReleaseDiagDevCtx(_In_opt_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    if (DevCtx != NULL) {
        ExReleaseRundownProtection(&g_DiagRundown);
    }
}

static VOID AppleAudio_DiagDelayMs(_In_ ULONG Ms) {
    if (Ms == 0U || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    LARGE_INTEGER interval;
    interval.QuadPart = -((LONGLONG)Ms * 10000LL);
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static VOID AppleAudio_HandleDiagStatus(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                        _In_ WDFREQUEST Request,
                                        _In_ size_t OutputBufferLength) {
    if (OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_STATUS_OUT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_STATUS_OUT), &outBuf, NULL);
    if (!NT_SUCCESS(status) || outBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    APPLE_AUDIO_DIAG_STATUS_OUT out;
    RtlZeroMemory(&out, sizeof(out));

    out.version         = APPLE_AUDIO_DIAG_ABI_VERSION;
    out.admac_sio_ready = (DevCtx->HardwareReady && DevCtx->AdmacBar.Va != NULL) ? 1U : 0U;
    out.admac_aop_ready = (DevCtx->AopAdmacReady && DevCtx->AopAdmacBar.Va != NULL) ? 1U : 0U;
    out.el2_ctrl_valid  = (DevCtx->El2CtrlValid && DevCtx->El2CtrlVa != NULL) ? 1U : 0U;

    if (DevCtx->El2CtrlValid && DevCtx->El2CtrlVa != NULL) {
        out.aop_mic_ctrl = READ_REGISTER_ULONG(
            (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_MIC_CTRL_OFF));
        out.aop_status = READ_REGISTER_ULONG(
            (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_STATUS_OFF));
    }

    ULONG spkCount = AppleAudio_SpeakerAmpCount(DevCtx);
    if (spkCount == 0U) {
        spkCount = DevCtx->Mca.speaker_channels;
    }
    out.speaker_count = (uint8_t)((spkCount > 0xFFU) ? 0xFFU : spkCount);

    (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    for (ULONG i = 0U; i < 4U; ++i) {
        AppleAudio_SpeakerReadDiagBytes(DevCtx, i, &out.sn012776_rev[i], &out.sn012776_pwr[i]);
    }

    if (DevCtx->HeadphoneCodecReady) {
        RtlCopyMemory(out.cs42l84_devid,
                      DevCtx->HeadphoneCodec.devid_raw,
                      sizeof(out.cs42l84_devid));
        out.cs42l84_jack_state = (uint8_t)DevCtx->HeadphoneCodec.jack_state;
    }
    KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);

    out.dsp_q31_active = DevCtx->SpeakerDspReady ? 1U : 0U;
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        out.dsp_fault_flags = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }
    out.active_out_route = (uint8_t)DevCtx->ActiveRoute;
    out.active_cap_route = (uint8_t)DevCtx->ActiveCaptureRoute;

    RtlCopyMemory(outBuf, &out, sizeof(out));
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
}

static VOID AppleAudio_HandleDiagTestTone(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                          _In_ WDFREQUEST Request,
                                          _In_ size_t InputBufferLength,
                                          _In_ size_t OutputBufferLength) {
    if (InputBufferLength < sizeof(APPLE_AUDIO_DIAG_TONE_IN) ||
        OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_TONE_OUT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    PVOID inBuf = NULL;
    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_TONE_IN), &inBuf, NULL);
    if (!NT_SUCCESS(status) || inBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_TONE_OUT), &outBuf, NULL);
    if (!NT_SUCCESS(status) || outBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    APPLE_AUDIO_DIAG_TONE_IN in;
    RtlCopyMemory(&in, inBuf, sizeof(in));

    if (in.route > 1U) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    ULONG durationMs = in.duration_ms;
    if (durationMs < APPLE_DSP_DIAG_TONE_MIN_MS) {
        durationMs = APPLE_DSP_DIAG_TONE_MIN_MS;
    } else if (durationMs > APPLE_DSP_DIAG_TONE_MAX_MS) {
        durationMs = APPLE_DSP_DIAG_TONE_MAX_MS;
    }

    ULONG freqHz = in.freq_hz;
    if (freqHz < APPLE_DSP_DIAG_TONE_MIN_HZ) {
        freqHz = APPLE_DSP_DIAG_TONE_MIN_HZ;
    } else if (freqHz > APPLE_DSP_DIAG_TONE_MAX_HZ) {
        freqHz = APPLE_DSP_DIAG_TONE_MAX_HZ;
    }

    APPLE_AUDIO_DIAG_TONE_OUT out;
    RtlZeroMemory(&out, sizeof(out));

    if (DevCtx->Duplex.Active) {
        out.status = APPLE_AUD_ERR_BUSY;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    /* Fail-closed: if Speaker DSP already has a latched fault trip, refuse unmute */
    if (in.route == 0U && DevCtx->SpeakerDspReady) {
        uint32_t preTrip = SPEAKER_TRIP_NONE;
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            preTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
            if (preTrip != SPEAKER_TRIP_NONE) {
                (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
            }
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        if (preTrip != SPEAKER_TRIP_NONE) {
            if (DevCtx->SpeakerAmpsReady) {
                (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
                (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
                KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
            }
            out.status          = APPLE_AUD_ERR_SAFETY_TRIP;
            out.dsp_fault_flags = preTrip;
            out.dma_submitted   = 0U;
            out.hw_muted_after  = 1U;
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            return;
        }
    }

    ULONG totalFrames = (APPLE_AUDIO_DEFAULT_RATE * durationMs) / 1000U;
    BOOLEAN renderBusy = FALSE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
    renderBusy = (DevCtx->ActiveRenderStream != NULL && DevCtx->ActiveRenderStream->Running)
                     ? TRUE
                     : FALSE;
    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

    BOOLEAN canDma = (DevCtx->HardwareReady &&
                      DevCtx->AdmacBar.Va != NULL &&
                      !renderBusy &&
                      (!DevCtx->iop_audio_mode || DevCtx->IopAudioReady || DevCtx->El2AopAudioMode))
                         ? TRUE
                         : FALSE;
    if (in.route == 0U) {
        if (!DevCtx->SpeakerDspReady ||
            !DevCtx->SpeakerAmpsReady ||
            AppleAudio_SpeakerIsEmergencyMuted(DevCtx)) {
            canDma = FALSE;
        }
    } else {
        if (!DevCtx->HeadphoneCodecReady) {
            canDma = FALSE;
        }
    }

    apple_speaker_dsp_t *dsp = NULL;
    apple_speaker_dsp_t *tmpDsp = NULL;
    BOOLEAN usedLiveDsp = FALSE;
    int32_t prevMasterGain = APPLE_DSP_DEFAULT_SAFE_GAIN;

    if (in.route == 0U && DevCtx->SpeakerDspReady && !renderBusy) {
        dsp = &DevCtx->SpeakerDsp;
        usedLiveDsp = TRUE;
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        prevMasterGain = dsp->master_gain_target_q30;
        (void)apple_speaker_dsp_set_master_gain(dsp, APPLE_DSP_DEFAULT_SAFE_GAIN);
        (void)apple_speaker_dsp_set_mute(dsp, false);
        (void)apple_speaker_dsp_start_fade_in(dsp);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    } else {
        tmpDsp = (apple_speaker_dsp_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*tmpDsp), APPLE_AUDIO_POOL_TAG);
        if (tmpDsp == NULL) {
            WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
            return;
        }
        if (apple_speaker_dsp_init(tmpDsp,
                                   DevCtx->SocProfile,
                                   APPLE_AUDIO_DEFAULT_RATE,
                                   NULL,
                                   NULL) != APPLE_AUD_OK) {
            ExFreePoolWithTag(tmpDsp, APPLE_AUDIO_POOL_TAG);
            WdfRequestComplete(Request, STATUS_UNSUCCESSFUL);
            return;
        }
        (void)apple_speaker_dsp_set_master_gain(tmpDsp, APPLE_DSP_DEFAULT_SAFE_GAIN);
        (void)apple_speaker_dsp_set_mute(tmpDsp, false);
        (void)apple_speaker_dsp_start_fade_in(tmpDsp);
        dsp = tmpDsp;
    }

    ULONG spkCh = (dsp->num_channels > 0U && dsp->num_channels <= APPLE_AUDIO_MAX_SPEAKERS)
                      ? dsp->num_channels
                      : 4U;
    ULONG dmaCh = (in.route == 1U) ? 2U : spkCh;

    PVOID dmaRawAlloc = NULL;
    SIZE_T dmaRawSize = 0;
    MEMORY_CACHING_TYPE dmaCacheType = MmNonCached;
    PVOID dmaVa = NULL;
    PHYSICAL_ADDRESS dmaPa;
    dmaPa.QuadPart = 0;
    ULONG dmaBufBytes = 0U;
    ULONG dmaPeriodBytes = APPLE_AUDIO_PAGE_SIZE;

    if (canDma) {
        ULONG rawBytes = totalFrames * dmaCh * (ULONG)sizeof(int32_t);
        dmaBufBytes = (rawBytes + (dmaPeriodBytes - 1U)) & ~(dmaPeriodBytes - 1U);
        if (dmaBufBytes < (4U * dmaPeriodBytes)) {
            dmaBufBytes = 4U * dmaPeriodBytes;
        }

        NTSTATUS allocSt = AppleAudio_AllocUncachedDmaBuffer(
            dmaBufBytes, &dmaVa, &dmaPa, &dmaRawAlloc, &dmaRawSize, &dmaCacheType);
        if (!NT_SUCCESS(allocSt) || dmaVa == NULL) {
            canDma = FALSE;
        }
    }

    /* Generate safe -24 dBFS soft-ramped 48 kHz sine wave (integer LUT, 0 FPU)
     * and process EVERY frame through the REAL Q31 Speaker Protection DSP chain.
     */
    int32_t stereoChunk[64 * 2];
    int32_t spkChunk[64 * APPLE_AUDIO_MAX_SPEAKERS];
    uint32_t phase = 0U;
    int32_t peakWoofer = 0;
    int32_t peakTweeter = 0;
    ULONG done = 0U;

    while (done < totalFrames) {
        ULONG chunk = totalFrames - done;
        if (chunk > 64U) {
            chunk = 64U;
        }

        (void)apple_dsp_generate_diag_tone_stereo_q31(
            stereoChunk, chunk, done, totalFrames, APPLE_AUDIO_DEFAULT_RATE, freqHz, &phase);

        apple_aud_status_t dspSt;
        if (usedLiveDsp) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            dspSt = apple_dsp_process_block(dsp, stereoChunk, spkChunk, chunk);
            apple_dsp_measure_speaker_peaks(dsp, spkChunk, chunk, &peakWoofer, &peakTweeter);
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        } else {
            dspSt = apple_dsp_process_block(dsp, stereoChunk, spkChunk, chunk);
            apple_dsp_measure_speaker_peaks(dsp, spkChunk, chunk, &peakWoofer, &peakTweeter);
        }

        if (canDma && dmaVa != NULL) {
            if (in.route == 0U) {
                SIZE_T dstOff = (SIZE_T)done * (SIZE_T)spkCh * sizeof(int32_t);
                ULONG copyBytes = chunk * spkCh * (ULONG)sizeof(int32_t);
                if (DevCtx->El2AopAudioMode) {
                    apple_audio_pack_m4_s24_in_32(spkChunk, chunk * spkCh);
                }
                if (dstOff + (SIZE_T)copyBytes <= (SIZE_T)dmaBufBytes) {
                    AppleAudio_WriteUncachedDma((PUCHAR)dmaVa + dstOff, spkChunk, copyBytes);
                }
            } else {
                SIZE_T dstOff = (SIZE_T)done * 2U * sizeof(int32_t);
                ULONG copyBytes = chunk * 2U * (ULONG)sizeof(int32_t);
                if (dstOff + (SIZE_T)copyBytes <= (SIZE_T)dmaBufBytes) {
                    AppleAudio_WriteUncachedDma((PUCHAR)dmaVa + dstOff, stereoChunk, copyBytes);
                }
            }
        }

        done += chunk;
        if (dspSt == APPLE_AUD_ERR_SAFETY_TRIP) {
            break;
        }
    }

    if (canDma && dmaVa != NULL) {
        AppleAudio_DmaFullBarrier();
    }

    uint32_t faultFlags = SPEAKER_TRIP_NONE;
    if (usedLiveDsp) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        faultFlags = apple_speaker_dsp_get_trip_flags(dsp);
        (void)apple_speaker_dsp_set_master_gain(dsp, prevMasterGain);
        (void)apple_speaker_dsp_set_mute(dsp, true);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    } else {
        faultFlags = apple_speaker_dsp_get_trip_flags(dsp);
    }

    /* Optional bounded safe DMA playback pass when hardware is ready & 0 faults */
    if (canDma && dmaVa != NULL && faultFlags == SPEAKER_TRIP_NONE) {
        ULONG cluster = (in.route == 1U) ? MCA_CLUSTER_HEADPHONE : MCA_CLUSTER_SPEAKER;
        ULONG admacCh = (in.route == 1U)
                            ? apple_admac_headphone_tx_ch_for_soc(DevCtx->SocProfile)
                            : APPLE_T8112_ADMAC_SPK_TX_CH;
        ULONG el2DiagBit = (in.route == 1U) ? APPLE_EL2_AOP_AUD_BIT_COUT : APPLE_EL2_AOP_AUD_BIT_SPKR;
        InterlockedIncrement(&DevCtx->DiagActive);

        BOOLEAN el2PoweredOk = TRUE;
        if (DevCtx->El2AopAudioMode) {
            el2PoweredOk = AppleAudio_SetEl2AopAudioStream(DevCtx, el2DiagBit, TRUE);
        }

        /* Prepare MCA clocks FIRST -> bring up amps or CS42L84 PLL/DAC -> start ADMAC -> enable SERDES */
        (void)apple_mca_prepare_tx(&DevCtx->Mca, cluster);

        BOOLEAN outputEnabled = FALSE;
        uint8_t prevHpTarget = 0U;
        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        prevHpTarget = DevCtx->HeadphoneCodec.target_vol;
        if (el2PoweredOk && in.route == 0U) {
            uint32_t curTrip = SPEAKER_TRIP_NONE;
            {
                KIRQL dspIrql;
                KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                curTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
                KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
            }
            if (!AppleAudio_SpeakerIsEmergencyMuted(DevCtx) &&
                curTrip == SPEAKER_TRIP_NONE &&
                AppleAudio_SpeakerSoftStart(DevCtx, SN012776_DVC_SAFE_START) == APPLE_AUD_OK) {
                outputEnabled = TRUE;
            }
        } else if (el2PoweredOk) {
            DevCtx->HeadphoneCodec.target_vol = 0x30U; /* Safe -24 dB DAC (-48 dB total w/ -24 dBFS diag tone) */
            uint32_t hpBclk = DevCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz;
            if (apple_cs42l84_start_playback(&DevCtx->HeadphoneCodec, APPLE_AUDIO_DEFAULT_RATE, hpBclk) == APPLE_AUD_OK) {
                outputEnabled = TRUE;
            }
        }
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);

        apple_aud_status_t admacSt = APPLE_AUD_ERR_NOT_READY;
        if (outputEnabled) {
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            admacSt = apple_admac_configure_cyclic(
                &DevCtx->Admac,
                ADMAC_DIR_TX,
                admacCh,
                (uint64_t)dmaPa.QuadPart,
                dmaBufBytes,
                dmaPeriodBytes,
                32U,
                dmaCh);
            if (admacSt == APPLE_AUD_OK) {
                admacSt = apple_admac_start(&DevCtx->Admac, ADMAC_DIR_TX, admacCh);
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        if (outputEnabled && admacSt == APPLE_AUD_OK) {
            (void)apple_mca_enable_tx_serdes(&DevCtx->Mca, cluster);
            out.dma_submitted = 1U;
            ULONG maxSteps = (durationMs / 10U) + 2U;
            if (maxSteps > 60U) {
                maxSteps = 60U;
            }
            for (ULONG step = 0U; step < maxSteps; ++step) {
                AppleAudio_DiagDelayMs(10U);
                if (step == 2U && in.route == 0U && DevCtx->SpeakerAmpsReady &&
                    DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_SN012776 &&
                    DevCtx->SpeakerAmps.amp_count > 0U &&
                    DevCtx->SpeakerAmps.i2c.read_reg != NULL) {
                    const apple_sn012776_amp_t *a0 = &DevCtx->SpeakerAmps.amps[0];
                    uint8_t clr = 0;
                    /* Clear any pre-playback startup latches + pulse IRQZ_CLR while ADMAC is running */
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x49U, &clr);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x4AU, &clr);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x4BU, &clr);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x4FU, &clr);
                    if (DevCtx->SpeakerAmps.i2c.write_reg != NULL) {
                        (void)DevCtx->SpeakerAmps.i2c.write_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x5CU, 0x1DU);
                        (void)DevCtx->SpeakerAmps.i2c.write_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x5CU, 0x19U);
                    }
                }
                if (step == 6U && in.route == 0U && DevCtx->SpeakerAmpsReady &&
                    DevCtx->SpeakerAmpModel == APPLE_AMP_MODEL_SN012776 &&
                    DevCtx->SpeakerAmps.amp_count > 0U &&
                    DevCtx->SpeakerAmps.i2c.read_reg != NULL) {
                    const apple_sn012776_amp_t *a0 = &DevCtx->SpeakerAmps.amps[0];
                    uint8_t r02 = 0, r03 = 0, r1a = 0, r08 = 0;
                    uint8_t r09 = 0, r0a = 0, r0c = 0, r5c = 0;
                    uint8_t r42 = 0, r43 = 0, r49 = 0, r4a = 0;
                    uint8_t r68 = 0, r69 = 0, r4b = 0, r4f = 0;
                    uint8_t r52 = 0, r54 = 0, r56 = 0, r7d = 0;
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x02U, &r02);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x03U, &r03);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x1AU, &r1a);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x08U, &r08);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x09U, &r09);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x0AU, &r0a);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x0CU, &r0c);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x5CU, &r5c);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x42U, &r42);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x43U, &r43);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x49U, &r49);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x4AU, &r4a);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x68U, &r68);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x69U, &r69);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x4BU, &r4b);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x4FU, &r4f);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x52U, &r52);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x54U, &r54);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x56U, &r56);
                    (void)DevCtx->SpeakerAmps.i2c.read_reg(DevCtx->SpeakerAmps.i2c.ctx, a0->desc.i2c_bus, a0->desc.i2c_addr, 0x7DU, &r7d);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpAct0",
                        ((ULONG)r02 << 24) | ((ULONG)r03 << 16) | ((ULONG)r1a << 8) | (ULONG)r08);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpAct1",
                        ((ULONG)r09 << 24) | ((ULONG)r0a << 16) | ((ULONG)r0c << 8) | (ULONG)r5c);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpLive",
                        ((ULONG)r42 << 24) | ((ULONG)r43 << 16) | ((ULONG)r49 << 8) | (ULONG)r4a);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDet",
                        ((ULONG)r68 << 24) | ((ULONG)r69 << 16) | ((ULONG)r4b << 8) | (ULONG)r4f);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpSar",
                        ((ULONG)r52 << 24) | ((ULONG)r54 << 16) | ((ULONG)r56 << 8) | (ULONG)r7d);
                    if (DevCtx->Admac.mmio.read32 != NULL) {
                        uint32_t txEn  = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_TX_EN);
                        uint32_t cCtl  = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_CTL);
                        uint32_t cSt   = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_REG_CHAN_INTSTATUS(0U, DevCtx->Admac.irq_index));
                        uint32_t cBw   = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_BUS_WIDTH);
                        uint32_t cCarv = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_SRAM_CARVEOUT);
                        uint32_t cFifo = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_FIFOCTL);
                        uint32_t cDr   = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_DESC_RING);
                        uint32_t cRr   = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_REPORT_RING);
                        uint32_t cRes  = DevCtx->Admac.mmio.read32(DevCtx->Admac.mmio.ctx, ADMAC_CHAN_BASE(0U) + ADMAC_CHAN_RESIDUE);
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDma0",
                            ((txEn & 0xFFU) << 24) | ((cSt & 0xFFU) << 16) | ((cBw & 0xFFU) << 8) | (cCtl & 0xFFU));
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDma1",
                            ((cDr & 0xFFFFU) << 16) | (cRr & 0xFFFFU));
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDma2", cRes);
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDmaCarv", cCarv);
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDmaFifo", cFifo);
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDmaHi", (ULONG)(dmaPa.QuadPart >> 32));
                        AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioAmpDmaLo", (ULONG)(dmaPa.QuadPart & 0xFFFFFFFFULL));
                    }
                }
                {
                    uint32_t txm = 0U, rxm = 0U;
                    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
                    if (DevCtx->AdmacInterrupt != NULL) {
                        WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
                    }
                    (void)apple_admac_handle_irq(&DevCtx->Admac, &txm, &rxm);
                    if (DevCtx->AdmacInterrupt != NULL) {
                        WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
                    }
                    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
                }
                if (in.route == 0U) {
                    uint32_t liveTrip = SPEAKER_TRIP_NONE;
                    {
                        KIRQL dspIrql;
                        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                        liveTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
                        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
                    }
                    if (AppleAudio_SpeakerIsEmergencyMuted(DevCtx) || liveTrip != SPEAKER_TRIP_NONE) {
                        faultFlags |= liveTrip;
                        break;
                    }
                }
            }
        }

        /* Mandatory teardown: ALWAYS mute codec/amps BEFORE stopping MCA clocks + ADMAC */
        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        if (in.route == 0U) {
            {
                KIRQL dspIrql;
                KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
                KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
            }
            (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
        } else {
            (void)apple_cs42l84_stop_playback(&DevCtx->HeadphoneCodec);
            DevCtx->HeadphoneCodec.target_vol = prevHpTarget;
        }
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
        (void)apple_mca_stop_tx(&DevCtx->Mca, cluster);

        if (!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered) {
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            (void)apple_admac_stop(&DevCtx->Admac, ADMAC_DIR_TX, admacCh);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }
        if (DevCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, el2DiagBit, FALSE);
        }

        InterlockedDecrement(&DevCtx->DiagActive);
    }

    /* Non-negotiable safety invariant: ALWAYS leave speakers safely muted after tone! */
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }
    BOOLEAN allMuted = TRUE;
    if (DevCtx->SpeakerAmpsReady) {
        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        if (!AppleAudio_SpeakerIsAllMuted(DevCtx)) {
            (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
        }
        allMuted = AppleAudio_SpeakerIsAllMuted(DevCtx);
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
    }

    if (dmaRawAlloc != NULL) {
        AppleAudio_FreeUncachedDmaBuffer(dmaRawAlloc, dmaRawSize, dmaCacheType);
        dmaRawAlloc = NULL;
        dmaRawSize  = 0;
    }
    if (tmpDsp != NULL) {
        ExFreePoolWithTag(tmpDsp, APPLE_AUDIO_POOL_TAG);
        tmpDsp = NULL;
    }

    out.status           = (faultFlags != SPEAKER_TRIP_NONE) ? APPLE_AUD_ERR_SAFETY_TRIP : APPLE_AUD_OK;
    out.frames_generated = done;
    out.peak_q31_woofer  = peakWoofer;
    out.peak_q31_tweeter = peakTweeter;
    out.dsp_fault_flags  = faultFlags;
    out.hw_muted_after   = allMuted ? 1U : 0U;

    RtlCopyMemory(outBuf, &out, sizeof(out));
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
}

static VOID AppleAudio_HandleDiagCaptureMic(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                            _In_ WDFREQUEST Request,
                                            _In_ size_t InputBufferLength,
                                            _In_ size_t OutputBufferLength) {
    if (InputBufferLength < sizeof(APPLE_AUDIO_DIAG_MIC_IN) ||
        OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_MIC_OUT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    PVOID inBuf = NULL;
    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_MIC_IN), &inBuf, NULL);
    if (!NT_SUCCESS(status) || inBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_MIC_OUT), &outBuf, NULL);
    if (!NT_SUCCESS(status) || outBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    APPLE_AUDIO_DIAG_MIC_IN in;
    RtlCopyMemory(&in, inBuf, sizeof(in));

    if (in.source > 1U) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    ULONG durationMs = in.duration_ms;
    if (durationMs < APPLE_DSP_DIAG_TONE_MIN_MS) {
        durationMs = APPLE_DSP_DIAG_TONE_MIN_MS;
    } else if (durationMs > APPLE_DSP_DIAG_TONE_MAX_MS) {
        durationMs = APPLE_DSP_DIAG_TONE_MAX_MS;
    }

    APPLE_AUDIO_DIAG_MIC_OUT out;
    RtlZeroMemory(&out, sizeof(out));

    BOOLEAN captureBusy = FALSE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
    captureBusy = (DevCtx->ActiveCaptureStream != NULL && DevCtx->ActiveCaptureStream->Running)
                      ? TRUE
                      : FALSE;
    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

    if (captureBusy || DevCtx->Duplex.Active) {
        out.status = APPLE_AUD_ERR_BUSY;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    ULONG targetFrames = (APPLE_AUDIO_DEFAULT_RATE * durationMs) / 1000U;
    ULONG periodBytes = APPLE_AUDIO_PAGE_SIZE;

    if (in.source == 0U) {
        /* Source 0: Built-in 3-mic AOP DMIC array (admac-aop-audio RX0 -> hw_ch 1, 3-ch FLOAT_LE) */
        if (!DevCtx->HardwareReady ||
            !DevCtx->AopAdmacReady ||
            DevCtx->AopAdmacBar.Va == NULL) {
            out.status        = APPLE_AUD_ERR_NOT_READY;
            out.aop_mic_ready = 0U;
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            return;
        }

        /* Always capture at least 500 ms on AOP DMIC so steady-state tail sits cleanly
         * past the ~160 ms PDM mic turn-on settle window. */
        ULONG aopDurationMs = (durationMs < 500U) ? 500U : durationMs;
        ULONG aopTargetFrames = (APPLE_AUDIO_DEFAULT_RATE * aopDurationMs) / 1000U;
        ULONG frameBytes = APPLE_AUDIO_MAX_DMIC_CH * (ULONG)sizeof(uint32_t); /* 12 bytes/frame */
        ULONG rawBytes = aopTargetFrames * frameBytes;
        ULONG bufBytes = (rawBytes + (periodBytes - 1U)) & ~(periodBytes - 1U);
        if (bufBytes < (4U * periodBytes)) {
            bufBytes = 4U * periodBytes;
        }

        PVOID dmaRawAlloc = NULL;
        SIZE_T dmaRawSize = 0;
        MEMORY_CACHING_TYPE dmaCacheType = MmNonCached;
        PVOID dmaVa = NULL;
        PHYSICAL_ADDRESS dmaPa;
        dmaPa.QuadPart = 0;
        NTSTATUS allocSt = AppleAudio_AllocUncachedDmaBuffer(
            bufBytes, &dmaVa, &dmaPa, &dmaRawAlloc, &dmaRawSize, &dmaCacheType);
        if (!NT_SUCCESS(allocSt) || dmaVa == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(allocSt) ? STATUS_INSUFFICIENT_RESOURCES : allocSt);
            return;
        }

        InterlockedIncrement(&DevCtx->DiagActive);

        /* 1. Power ON AOP mic via EL2 control page (+0x5C on M4 EL2 AOP mode, +0x30 on M2)
         * with bounded active poll. NEVER touch admac-leap-ns / admac-aop unless active! */
        BOOLEAN micReady = AppleAudio_SetEl2AopMicPower(DevCtx, TRUE);
        if (!micReady && DevCtx->El2CtrlValid && DevCtx->El2CtrlVa != NULL) {
            ULONG pollOff = DevCtx->El2AopAudioMode
                                ? APPLE_EL2_AOP_AUDIO_CTRL_OFF
                                : APPLE_EL2_AOP_MIC_CTRL_OFF;
            ULONG pollBit = DevCtx->El2AopAudioMode
                                ? (APPLE_EL2_AOP_AUD_BIT_HPAI << 8)
                                : (1U << 2);
            for (ULONG poll = 0U; poll < 10U; ++poll) {
                ULONG ctrl = READ_REGISTER_ULONG(
                    (PULONG)((PUCHAR)DevCtx->El2CtrlVa + pollOff));
                if ((ctrl & pollBit) != 0U) {
                    if (DevCtx->AopInterrupt != NULL) {
                        WdfInterruptAcquireLock(DevCtx->AopInterrupt);
                        DevCtx->AopMicPowered = TRUE;
                        WdfInterruptReleaseLock(DevCtx->AopInterrupt);
                    } else {
                        DevCtx->AopMicPowered = TRUE;
                    }
                    micReady = TRUE;
                    break;
                }
                AppleAudio_DiagDelayMs(5U);
            }
        }
        out.aop_mic_ready = micReady ? 1U : 0U;

        /* 2. Wait for AOP PDM mic turn-on + settle (20ms + 50ms per aop_audio) before ADMAC RX start */
        if (micReady && DevCtx->AopMicPowered && DevCtx->El2AopAudioMode) {
            AppleAudio_DiagDelayMs(80U);
        }

        /* 3. Configure & start bounded AdmacAop RX0 (hw_ch 1) burst ONLY if AOP mic is active */
        apple_aud_status_t admacSt = APPLE_AUD_ERR_NOT_READY;
        ULONG diagDescPre = 0U, diagUnk28 = 0U, diagRxSram = 0U, diagCarv = 0U, diagFifo = 0U, diagCtl = 0U;
        if (micReady && DevCtx->AopMicPowered) {
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            ULONG aopRxCh = apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile);
            admacSt = apple_admac_configure_aop_rx(
                &DevCtx->AdmacAop,
                aopRxCh,
                (uint64_t)dmaPa.QuadPart,
                bufBytes,
                periodBytes);
            if (admacSt == APPLE_AUD_OK) {
                admacSt = apple_admac_start(&DevCtx->AdmacAop, ADMAC_DIR_RX, aopRxCh);
                if (DevCtx->AdmacAop.mmio.read32 != NULL) {
                    uint32_t basePre = apple_admac_chan_base_for_soc(DevCtx->AdmacAop.soc, ADMAC_DIR_RX, aopRxCh);
                    diagDescPre = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, basePre + ADMAC_CHAN_DESC_RING);
                    diagUnk28   = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, ADMAC_M3_CTRL0);
                    diagRxSram  = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, ADMAC_RX_SRAM_SIZE);
                    diagCarv    = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, basePre + ADMAC_CHAN_SRAM_CARVEOUT);
                    diagFifo    = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, basePre + ADMAC_CHAN_FIFOCTL);
                    diagCtl     = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, ADMAC_CTL);
                }
            }
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        ULONGLONG totalCapturedBytes = 0ULL;
        ULONG diagDescRing = 0U, diagRptRing = 0U, diagResidue = 0U, diagRxEn = 0U, diagBw = 0U;
        if (admacSt == APPLE_AUD_OK) {
            ULONG maxSteps = ((aopDurationMs + 100U) / 10U) + 1U;
            if (maxSteps > 80U) {
                maxSteps = 80U;
            }
            for (ULONG step = 0U; step < maxSteps; ++step) {
                AppleAudio_DiagDelayMs(10U);
                uint64_t liveTotal = 0ULL;
                KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
                if (DevCtx->AopInterrupt != NULL) {
                    WdfInterruptAcquireLock(DevCtx->AopInterrupt);
                }
                {
                    uint32_t txm = 0U, rxm = 0U;
                    (void)apple_admac_handle_irq(&DevCtx->AdmacAop, &txm, &rxm);
                }
                if (apple_admac_get_total_bytes_live(&DevCtx->AdmacAop,
                                                     ADMAC_DIR_RX,
                                                     apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile),
                                                     &liveTotal) == APPLE_AUD_OK &&
                    liveTotal > totalCapturedBytes) {
                    totalCapturedBytes = liveTotal;
                }
                if (DevCtx->AopInterrupt != NULL) {
                    WdfInterruptReleaseLock(DevCtx->AopInterrupt);
                }
                KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

                if (totalCapturedBytes >= (ULONGLONG)rawBytes) {
                    break;
                }
            }

            /* 3. Snapshot live RX0 ring/residue & stop AdmacAop RX0 (hw_ch 1) cleanly */
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            if (DevCtx->AdmacAop.mmio.read32 != NULL) {
                ULONG aopRxChSnap = apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile);
                uint32_t baseSnap = apple_admac_chan_base_for_soc(DevCtx->AdmacAop.soc, ADMAC_DIR_RX, aopRxChSnap);
                diagRxEn     = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, ADMAC_RX_EN);
                diagDescRing = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, baseSnap + ADMAC_CHAN_DESC_RING);
                diagRptRing  = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, baseSnap + ADMAC_CHAN_REPORT_RING);
                diagResidue  = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, baseSnap + ADMAC_CHAN_RESIDUE);
                diagBw       = DevCtx->AdmacAop.mmio.read32(DevCtx->AdmacAop.mmio.ctx, baseSnap + ADMAC_CHAN_BUS_WIDTH);
            }
            (void)apple_admac_stop(&DevCtx->AdmacAop, ADMAC_DIR_RX,
                                   apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile));
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        /* 4. ALWAYS power OFF AOP mic cleanly (El2CtrlVa + 0x30 = 0) */
        (void)AppleAudio_SetEl2AopMicPower(DevCtx, FALSE);
        InterlockedDecrement(&DevCtx->DiagActive);

        if (admacSt != APPLE_AUD_OK) {
            out.status = (int32_t)admacSt;
        } else {
            AppleAudio_DmaFullBarrier();
            ULONG capturedBytes = (totalCapturedBytes > (ULONGLONG)bufBytes)
                                      ? bufBytes
                                      : (ULONG)totalCapturedBytes;
            ULONG capturedFrames = capturedBytes / frameBytes;
            if (capturedFrames > aopTargetFrames) {
                capturedFrames = aopTargetFrames;
            }
            out.dma_frames_captured = capturedFrames;

            {
                const volatile uint32_t *pChk = (const volatile uint32_t *)dmaVa;
                ULONG tailBase = (capturedFrames > 0U) ? (((capturedFrames * 3U) / 4U) * 3U) : 0U;
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRaw0", (capturedFrames > 0U) ? pChk[tailBase + 0U] : 0U);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRaw1", (capturedFrames > 0U) ? pChk[tailBase + 1U] : 0U);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRaw2", (capturedFrames > 0U) ? pChk[tailBase + 2U] : 0U);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicDmaHi", (ULONG)(dmaPa.QuadPart >> 32));
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicDmaLo", (ULONG)(dmaPa.QuadPart & 0xFFFFFFFFULL));
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRxEn", diagRxEn);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicDescRing", diagDescRing);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRptRing", diagRptRing);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicResidue", diagResidue);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicBusWidth", diagBw);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicTotalBytes", (ULONG)totalCapturedBytes);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicBarLen", DevCtx->AopAdmacBar.Length);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicDescPre", diagDescPre);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicUnk28", diagUnk28);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRxSram", diagRxSram);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicCarv", diagCarv);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicFifo", diagFifo);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicCtl", diagCtl);
            }

            if (capturedFrames > 0U) {
                ULONG copyBytes = capturedFrames * frameBytes;
                uint32_t *stagedF32 = (uint32_t *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, (SIZE_T)copyBytes, APPLE_AUDIO_POOL_TAG);
                int16_t *pcm16 = (int16_t *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED,
                    (SIZE_T)capturedFrames * sizeof(int16_t),
                    APPLE_AUDIO_POOL_TAG);
                if (stagedF32 != NULL && pcm16 != NULL) {
                    AppleAudio_ReadUncachedDma(stagedF32, dmaVa, copyBytes);

                    /* Steady-state tail starts halfway through capture (~250 ms for 500 ms capture,
                     * cleanly past the ~160 ms PDM settle window). Measure per-channel raw Q31 peaks
                     * for all 3 mics (1imi/2imi/3imi) and locate first non-zero frame (0 FPU). */
                    ULONG steadyStart = (capturedFrames >= 32U) ? (capturedFrames / 2U) : 0U;
                    ULONG steadyFrames = capturedFrames - steadyStart;
                    ULONG firstNzFrame = 0xFFFFFFFFU;
                    ULONG chPeak[3] = { 0U, 0U, 0U };
                    for (ULONG f = 0U; f < capturedFrames; ++f) {
                        SIZE_T base = (SIZE_T)f * 3U;
                        for (ULONG c = 0U; c < 3U; ++c) {
                            int32_t q = apple_dsp_f32_bits_to_q31(stagedF32[base + c]);
                            if (q != 0 && firstNzFrame == 0xFFFFFFFFU) {
                                firstNzFrame = f;
                            }
                            if (f >= steadyStart) {
                                ULONG mag = (q == (-APPLE_DSP_Q31_MAX - 1))
                                                ? (ULONG)APPLE_DSP_Q31_MAX
                                                : (ULONG)((q < 0) ? -q : q);
                                if (mag > chPeak[c]) {
                                    chPeak[c] = mag;
                                }
                            }
                        }
                    }
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicCh0Peak", chPeak[0]);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicCh1Peak", chPeak[1]);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicCh2Peak", chPeak[2]);
                    AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicFirstNzFrame", firstNzFrame);

                    {
                        KIRQL capIrql;
                        KeAcquireSpinLock(&DevCtx->CaptureDspLock, &capIrql);
                        apple_aop_beamformer_reset(&DevCtx->AopBeamformer);
                        (void)apple_aop_beamformer_process_f32_to_pcm16(
                            &DevCtx->AopBeamformer,
                            stagedF32,
                            pcm16,
                            capturedFrames,
                            1U,
                            APPLE_DSP_Q24_ONE,
                            false);
                        KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);
                    }
                    apple_audio_mic_stats_t stats;
                    (void)apple_audio_compute_pcm16_stats(
                        pcm16 + steadyStart, steadyFrames, &stats);
                    out.peak_pcm16      = stats.peak_pcm16;
                    out.rms_pcm16       = stats.rms_pcm16;
                    out.dc_offset_pcm16 = stats.dc_offset_pcm16;
                    out.nonzero_samples = stats.nonzero_samples;
                    RtlCopyMemory(out.samples_preview,
                                  stats.samples_preview,
                                  sizeof(out.samples_preview));
                    out.status = APPLE_AUD_OK;
                } else {
                    out.status = APPLE_AUD_ERR_IO;
                }
                if (pcm16 != NULL) {
                    ExFreePoolWithTag(pcm16, APPLE_AUDIO_POOL_TAG);
                }
                if (stagedF32 != NULL) {
                    ExFreePoolWithTag(stagedF32, APPLE_AUDIO_POOL_TAG);
                }
            } else {
                out.status = APPLE_AUD_ERR_TIMEOUT;
            }
        }

        AppleAudio_FreeUncachedDmaBuffer(dmaRawAlloc, dmaRawSize, dmaCacheType);
    } else {
        /* Source 1: CS42L84 3.5mm TRRS headset mic via admac-sio MCA2 RX (2-ch S32_LE) */
        if (!DevCtx->HardwareReady ||
            DevCtx->AdmacBar.Va == NULL ||
            !DevCtx->HeadphoneCodecReady ||
            (DevCtx->iop_audio_mode && !DevCtx->IopAudioReady && !DevCtx->El2AopAudioMode)) {
            out.status        = APPLE_AUD_ERR_NOT_READY;
            out.aop_mic_ready = 0U;
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            return;
        }

        ULONG frameBytes = 2U * (ULONG)sizeof(int32_t); /* 8 bytes/frame stereo S32_LE */
        ULONG rawBytes = targetFrames * frameBytes;
        ULONG bufBytes = (rawBytes + (periodBytes - 1U)) & ~(periodBytes - 1U);
        if (bufBytes < (4U * periodBytes)) {
            bufBytes = 4U * periodBytes;
        }

        PVOID dmaRawAlloc = NULL;
        SIZE_T dmaRawSize = 0;
        MEMORY_CACHING_TYPE dmaCacheType = MmNonCached;
        PVOID dmaVa = NULL;
        PHYSICAL_ADDRESS dmaPa;
        dmaPa.QuadPart = 0;
        NTSTATUS allocSt = AppleAudio_AllocUncachedDmaBuffer(
            bufBytes, &dmaVa, &dmaPa, &dmaRawAlloc, &dmaRawSize, &dmaCacheType);
        if (!NT_SUCCESS(allocSt) || dmaVa == NULL) {
            WdfRequestComplete(Request, NT_SUCCESS(allocSt) ? STATUS_INSUFFICIENT_RESOURCES : allocSt);
            return;
        }

        InterlockedIncrement(&DevCtx->DiagActive);

        BOOLEAN prevMicBias = FALSE;
        BOOLEAN cinReady = TRUE;
        if (DevCtx->El2AopAudioMode) {
            cinReady = AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_CIN, TRUE);
        }
        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        prevMicBias = DevCtx->HeadphoneCodec.mic_bias_active ? TRUE : FALSE;
        (void)apple_cs42l84_set_mic_bias(&DevCtx->HeadphoneCodec, true);
        out.aop_mic_ready = (DevCtx->HeadphoneCodec.mic_bias_active && cinReady) ? 1U : 0U;
        (void)apple_mca_start_rx(&DevCtx->Mca, MCA_CLUSTER_HEADPHONE);
        (void)apple_cs42l84_start_capture(
            &DevCtx->HeadphoneCodec,
            APPLE_AUDIO_DEFAULT_RATE,
            DevCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz);
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);

        ULONG hsRxCh = apple_admac_headset_rx_ch_for_soc(DevCtx->SocProfile);
        apple_aud_status_t admacSt = APPLE_AUD_ERR_NOT_READY;
        if (cinReady) {
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            admacSt = apple_admac_configure_cyclic(
                &DevCtx->Admac,
                ADMAC_DIR_RX,
                hsRxCh,
                (uint64_t)dmaPa.QuadPart,
                bufBytes,
                periodBytes,
                32U,
                2U);
            if (admacSt == APPLE_AUD_OK) {
                admacSt = apple_admac_start(&DevCtx->Admac, ADMAC_DIR_RX, hsRxCh);
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        ULONGLONG totalCapturedBytes = 0ULL;
        if (admacSt == APPLE_AUD_OK) {
            ULONG maxSteps = ((durationMs + 50U) / 10U) + 1U;
            if (maxSteps > 60U) {
                maxSteps = 60U;
            }
            for (ULONG step = 0U; step < maxSteps; ++step) {
                AppleAudio_DiagDelayMs(10U);
                uint64_t liveTotal = 0ULL;
                KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
                if (DevCtx->AdmacInterrupt != NULL) {
                    WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
                }
                {
                    uint32_t txm = 0U, rxm = 0U;
                    (void)apple_admac_handle_irq(&DevCtx->Admac, &txm, &rxm);
                }
                if (apple_admac_get_total_bytes_live(&DevCtx->Admac,
                                                     ADMAC_DIR_RX,
                                                     hsRxCh,
                                                     &liveTotal) == APPLE_AUD_OK &&
                    liveTotal > totalCapturedBytes) {
                    totalCapturedBytes = liveTotal;
                }
                if (DevCtx->AdmacInterrupt != NULL) {
                    WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
                }
                KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

                if (totalCapturedBytes >= (ULONGLONG)rawBytes) {
                    break;
                }
            }

            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            (void)apple_admac_stop(&DevCtx->Admac, ADMAC_DIR_RX, hsRxCh);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        (void)apple_cs42l84_stop_capture(&DevCtx->HeadphoneCodec);
        (void)apple_mca_stop_rx(&DevCtx->Mca, MCA_CLUSTER_HEADPHONE);
        if (DevCtx->El2AopAudioMode) {
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, APPLE_EL2_AOP_AUD_BIT_CIN, FALSE);
        }
        if (!prevMicBias) {
            (void)apple_cs42l84_set_mic_bias(&DevCtx->HeadphoneCodec, false);
        }
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
        InterlockedDecrement(&DevCtx->DiagActive);

        if (admacSt != APPLE_AUD_OK) {
            out.status = (int32_t)admacSt;
        } else {
            AppleAudio_DmaFullBarrier();
            {
                const volatile uint32_t *pChk = (const volatile uint32_t *)dmaVa;
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRaw0", pChk[0]);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRaw1", pChk[1]);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicRaw2", pChk[128]);
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicDmaHi", (ULONG)(dmaPa.QuadPart >> 32));
                AppleAudio_WriteDiagRegUlong(DevCtx->Device, L"AudioMicDmaLo", (ULONG)(dmaPa.QuadPart & 0xFFFFFFFFULL));
            }
            ULONG capturedBytes = (totalCapturedBytes > (ULONGLONG)bufBytes)
                                      ? bufBytes
                                      : (ULONG)totalCapturedBytes;
            ULONG capturedFrames = capturedBytes / frameBytes;
            if (capturedFrames > targetFrames) {
                capturedFrames = targetFrames;
            }
            out.dma_frames_captured = capturedFrames;

            if (capturedFrames > 0U) {
                ULONG copyBytes = capturedFrames * frameBytes;
                int32_t *stagedS32 = (int32_t *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, (SIZE_T)copyBytes, APPLE_AUDIO_POOL_TAG);
                int16_t *pcm16 = (int16_t *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED,
                    (SIZE_T)capturedFrames * sizeof(int16_t),
                    APPLE_AUDIO_POOL_TAG);
                if (stagedS32 != NULL && pcm16 != NULL) {
                    AppleAudio_ReadUncachedDma(stagedS32, dmaVa, copyBytes);
                    (void)apple_audio_s32_stereo_to_mono_pcm16(
                        stagedS32, pcm16, capturedFrames);
                    apple_audio_mic_stats_t stats;
                    (void)apple_audio_compute_pcm16_stats(pcm16, capturedFrames, &stats);
                    out.peak_pcm16      = stats.peak_pcm16;
                    out.rms_pcm16       = stats.rms_pcm16;
                    out.dc_offset_pcm16 = stats.dc_offset_pcm16;
                    out.nonzero_samples = stats.nonzero_samples;
                    RtlCopyMemory(out.samples_preview,
                                  stats.samples_preview,
                                  sizeof(out.samples_preview));
                    out.status = APPLE_AUD_OK;
                } else {
                    out.status = APPLE_AUD_ERR_IO;
                }
                if (pcm16 != NULL) {
                    ExFreePoolWithTag(pcm16, APPLE_AUDIO_POOL_TAG);
                }
                if (stagedS32 != NULL) {
                    ExFreePoolWithTag(stagedS32, APPLE_AUDIO_POOL_TAG);
                }
            } else {
                out.status = APPLE_AUD_ERR_TIMEOUT;
            }
        }

        AppleAudio_FreeUncachedDmaBuffer(dmaRawAlloc, dmaRawSize, dmaCacheType);
    }

    RtlCopyMemory(outBuf, &out, sizeof(out));
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
}

/* Shared helper (caller holds DiagMutex): unconditionally tears down any active
 * WinPE full-duplex streaming session, mutes DSP + SN012776/CS42L84, stops MCA &
 * both ADMAC controllers, powers off AOP mic, and frees both uncached DMA rings.
 */
static VOID AppleAudio_StopDiagDuplexLocked(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                            _Out_opt_ PAPPLE_AUDIO_DIAG_DUPLEX_STOP_OUT StopOut) {
    APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT out;
    RtlZeroMemory(&out, sizeof(out));

    BOOLEAN wasActive = DevCtx->Duplex.Active;
    ULONG route       = DevCtx->Duplex.Route;
    ULONG txCluster   = DevCtx->Duplex.TxCluster;
    ULONG txAdmacCh   = DevCtx->Duplex.TxAdmacCh;
    BOOLEAN rxActive  = DevCtx->Duplex.RxActive;
    int32_t prevGain  = DevCtx->Duplex.PrevDspMasterGain;
    ULONGLONG totalTx = DevCtx->Duplex.TotalTxFrames;
    ULONGLONG totalRx = DevCtx->Duplex.TotalRxFrames;

    /* 1. Unconditionally soft-mute Speaker DSP & codecs/amps BEFORE stopping MCA clocks */
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
        if (wasActive && prevGain > 0) {
            (void)apple_speaker_dsp_set_master_gain(&DevCtx->SpeakerDsp, prevGain);
        }
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }
    (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    if (DevCtx->SpeakerAmpsReady) {
        (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
    }
    if (wasActive && route == 1U && DevCtx->HeadphoneCodecReady) {
        (void)apple_cs42l84_stop_playback(&DevCtx->HeadphoneCodec);
    }
    KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);

    if (wasActive) {
        KIRQL oldIrql;

        /* 2. Stop MCA TX & ADMAC TX */
        if (DevCtx->McaBar.Va != NULL || DevCtx->El2AopAudioMode) {
            (void)apple_mca_stop_tx(&DevCtx->Mca, txCluster);
        }
        if (DevCtx->AdmacBar.Va != NULL && (!DevCtx->El2AopAudioMode || DevCtx->AopBasePowered)) {
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            (void)apple_admac_stop(&DevCtx->Admac, ADMAC_DIR_TX, txAdmacCh);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }
        if (DevCtx->El2AopAudioMode) {
            ULONG txBit = (route == 1U) ? APPLE_EL2_AOP_AUD_BIT_COUT : APPLE_EL2_AOP_AUD_BIT_SPKR;
            (void)AppleAudio_SetEl2AopAudioStream(DevCtx, txBit, FALSE);
        }

        /* 3. Stop ADMAC AOP RX & power OFF AOP mic (+0x30 = 0) */
        if (rxActive && DevCtx->AopAdmacBar.Va != NULL && DevCtx->AopMicPowered) {
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            (void)apple_admac_stop(&DevCtx->AdmacAop, ADMAC_DIR_RX,
                                   apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile));
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }
        if (DevCtx->AopMicPowered) {
            (void)AppleAudio_SetEl2AopMicPower(DevCtx, FALSE);
        }

        /* 4. Free both 16 KiB-aligned uncached cyclic DMA rings */
        if (DevCtx->Duplex.TxRawAlloc != NULL) {
            AppleAudio_FreeUncachedDmaBuffer(
                DevCtx->Duplex.TxRawAlloc, DevCtx->Duplex.TxRawSize, DevCtx->Duplex.TxCacheType);
        }
        if (DevCtx->Duplex.RxRawAlloc != NULL) {
            AppleAudio_FreeUncachedDmaBuffer(
                DevCtx->Duplex.RxRawAlloc, DevCtx->Duplex.RxRawSize, DevCtx->Duplex.RxCacheType);
        }

        RtlZeroMemory(&DevCtx->Duplex, sizeof(DevCtx->Duplex));
        InterlockedDecrement(&DevCtx->DiagActive);
    }

    /* Verify all initialized speaker amps are muted after teardown */
    BOOLEAN allMuted = TRUE;
    if (DevCtx->SpeakerAmpsReady) {
        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        allMuted = AppleAudio_SpeakerIsAllMuted(DevCtx);
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
    }

    uint32_t faultFlags = SPEAKER_TRIP_NONE;
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        faultFlags = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }

    out.status          = APPLE_AUD_OK;
    out.hw_muted_after  = allMuted ? 1U : 0U;
    out.dsp_fault_flags = faultFlags;
    out.total_tx_frames = (totalTx > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)totalTx;
    out.total_rx_frames = (totalRx > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)totalRx;

    if (StopOut != NULL) {
        *StopOut = out;
    }
}

static VOID AppleAudio_HandleDiagDuplexStart(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                             _In_ WDFREQUEST Request,
                                             _In_ size_t InputBufferLength,
                                             _In_ size_t OutputBufferLength) {
    if (InputBufferLength < sizeof(APPLE_AUDIO_DIAG_DUPLEX_START_IN) ||
        OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_DUPLEX_START_OUT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    PVOID inBuf = NULL;
    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_DUPLEX_START_IN), &inBuf, NULL);
    if (!NT_SUCCESS(status) || inBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_DUPLEX_START_OUT), &outBuf, NULL);
    if (!NT_SUCCESS(status) || outBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    APPLE_AUDIO_DIAG_DUPLEX_START_IN in;
    RtlCopyMemory(&in, inBuf, sizeof(in));

    APPLE_AUDIO_DIAG_DUPLEX_START_OUT out;
    RtlZeroMemory(&out, sizeof(out));

    if (in.route > 1U) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    ULONG sampleRate = (in.sample_rate_hz == 0U) ? APPLE_AUDIO_DEFAULT_RATE : in.sample_rate_hz;
    if (sampleRate != 48000U) {
        out.status = APPLE_AUD_ERR_UNSUPPORTED;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    ULONG volPct = (in.volume_pct > 100U) ? 100U : in.volume_pct;

    /* Cleanly stop any prior duplex session before starting a fresh one */
    if (DevCtx->Duplex.Active) {
        AppleAudio_StopDiagDuplexLocked(DevCtx, NULL);
    }

    BOOLEAN streamBusy = FALSE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
    if ((DevCtx->ActiveRenderStream != NULL && DevCtx->ActiveRenderStream->Running) ||
        (DevCtx->ActiveCaptureStream != NULL && DevCtx->ActiveCaptureStream->Running)) {
        streamBusy = TRUE;
    }
    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

    if (streamBusy) {
        out.status = APPLE_AUD_ERR_BUSY;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    if (!DevCtx->HardwareReady || DevCtx->AdmacBar.Va == NULL ||
        (!DevCtx->iop_audio_mode && DevCtx->McaBar.Va == NULL) ||
        (DevCtx->iop_audio_mode && !DevCtx->IopAudioReady && !DevCtx->El2AopAudioMode)) {
        out.status = APPLE_AUD_ERR_NOT_READY;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    /* Fail-closed speaker safety gate */
    if (in.route == 0U) {
        if (!DevCtx->SpeakerDspReady || !DevCtx->SpeakerAmpsReady) {
            out.status = APPLE_AUD_ERR_NOT_READY;
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            return;
        }
        uint32_t preTrip = SPEAKER_TRIP_NONE;
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            preTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
            if (preTrip != SPEAKER_TRIP_NONE || AppleAudio_SpeakerIsEmergencyMuted(DevCtx)) {
                (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, true);
            }
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        if (preTrip != SPEAKER_TRIP_NONE || AppleAudio_SpeakerIsEmergencyMuted(DevCtx)) {
            (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
            (void)AppleAudio_SpeakerSoftMuteAll(DevCtx);
            KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
            out.status          = APPLE_AUD_ERR_SAFETY_TRIP;
            out.dsp_fault_flags = preTrip;
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            return;
        }
    } else if (!DevCtx->HeadphoneCodecReady) {
        out.status = APPLE_AUD_ERR_NOT_READY;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    /* Allocate two 16 KiB-aligned MmNonCached cyclic DMA rings (240 KiB each:
     * exact multiple of 16 KiB AND 8/12/16/24-byte frame widths -> zero wrap drift!).
     */
    ULONG ringBytes   = APPLE_AUDIO_DIAG_DUPLEX_RING_BYTES;
    ULONG periodBytes = APPLE_AUDIO_PAGE_SIZE;

    PVOID txRawAlloc = NULL, rxRawAlloc = NULL;
    SIZE_T txRawSize = 0, rxRawSize = 0;
    MEMORY_CACHING_TYPE txCacheType = MmNonCached, rxCacheType = MmNonCached;
    PVOID txVa = NULL, rxVa = NULL;
    PHYSICAL_ADDRESS txPa, rxPa;
    txPa.QuadPart = 0;
    rxPa.QuadPart = 0;

    NTSTATUS allocSt = AppleAudio_AllocUncachedDmaBuffer(
        ringBytes, &txVa, &txPa, &txRawAlloc, &txRawSize, &txCacheType);
    if (!NT_SUCCESS(allocSt) || txVa == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(allocSt) ? STATUS_INSUFFICIENT_RESOURCES : allocSt);
        return;
    }
    allocSt = AppleAudio_AllocUncachedDmaBuffer(
        ringBytes, &rxVa, &rxPa, &rxRawAlloc, &rxRawSize, &rxCacheType);
    if (!NT_SUCCESS(allocSt) || rxVa == NULL) {
        AppleAudio_FreeUncachedDmaBuffer(txRawAlloc, txRawSize, txCacheType);
        WdfRequestComplete(Request, NT_SUCCESS(allocSt) ? STATUS_INSUFFICIENT_RESOURCES : allocSt);
        return;
    }

    /* Map volume_pct (0..100) safely through Q30 DSP master gain + SN012776 DVC (0 FPU).
     * At 60%: DSP gain = 52% (-5.7 dB), SN012776 DVC = 0x1B (-13.5 dB) -> clearly audible
     * yet safely within speaker excursion & thermal envelopes.
     */
    int32_t dspGainQ30 = 0;
    uint8_t targetDvc  = SN012776_DVC_MUTE;
    uint8_t hpTargetVol = CS42L84_HP_VOL_MUTE;
    if (volPct > 0U) {
        ULONG gainPct = 10U + ((volPct * 70U) / 100U); /* 10% .. 80% */
        dspGainQ30 = (int32_t)(((int64_t)APPLE_DSP_Q30_ONE * (int64_t)gainPct) / 100LL);
        targetDvc  = (uint8_t)(0x08U + (((100U - volPct) * 48U) / 100U));
        hpTargetVol = (uint8_t)(APPLE_AUDIO_HP_CS42_HEADROOM_STEPS + (((100U - volPct) * 52U) / 100U));
    }

    ULONG spkCh = (DevCtx->SpeakerDsp.num_channels > 0U &&
                   DevCtx->SpeakerDsp.num_channels <= APPLE_AUDIO_MAX_SPEAKERS)
                      ? DevCtx->SpeakerDsp.num_channels
                      : 4U;
    ULONG txCluster = (in.route == 1U) ? MCA_CLUSTER_HEADPHONE : MCA_CLUSTER_SPEAKER;
    ULONG txAdmacCh = (in.route == 1U)
                          ? apple_admac_headphone_tx_ch_for_soc(DevCtx->SocProfile)
                          : APPLE_T8112_ADMAC_SPK_TX_CH;
    ULONG txCh      = (in.route == 1U) ? 2U : spkCh;

    /* Populate Duplex state and mark DiagActive BEFORE starting HW */
    RtlZeroMemory(&DevCtx->Duplex, sizeof(DevCtx->Duplex));
    DevCtx->Duplex.Active            = TRUE;
    DevCtx->Duplex.SampleRateHz      = sampleRate;
    DevCtx->Duplex.Route             = in.route;
    DevCtx->Duplex.TxCluster         = txCluster;
    DevCtx->Duplex.TxAdmacCh         = txAdmacCh;
    DevCtx->Duplex.TxChannels        = txCh;
    DevCtx->Duplex.RxChannels        = 0U;
    int32_t savedDspPrevGain = APPLE_DSP_DEFAULT_SAFE_GAIN;
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        savedDspPrevGain = DevCtx->SpeakerDsp.master_gain_target_q30;
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }
    DevCtx->Duplex.PrevDspMasterGain = savedDspPrevGain;
    DevCtx->Duplex.TxRawAlloc          = txRawAlloc;
    DevCtx->Duplex.TxRawSize           = txRawSize;
    DevCtx->Duplex.TxCacheType         = txCacheType;
    DevCtx->Duplex.TxVa                = txVa;
    DevCtx->Duplex.TxPa                = txPa;
    DevCtx->Duplex.TxBufBytes          = ringBytes;
    DevCtx->Duplex.TxPeriodBytes       = periodBytes;
    DevCtx->Duplex.TxWriteOffset       = 2U * periodBytes; /* 2 periods (~42.7 ms) silence lead-in */
    DevCtx->Duplex.TxWrittenTotalBytes = (ULONGLONG)(2U * periodBytes);
    DevCtx->Duplex.RxRawAlloc          = rxRawAlloc;
    DevCtx->Duplex.RxRawSize           = rxRawSize;
    DevCtx->Duplex.RxCacheType         = rxCacheType;
    DevCtx->Duplex.RxVa                = rxVa;
    DevCtx->Duplex.RxPa                = rxPa;
    DevCtx->Duplex.RxBufBytes          = ringBytes;
    DevCtx->Duplex.RxPeriodBytes       = periodBytes;
    InterlockedIncrement(&DevCtx->DiagActive);

    /* 1. Power AOP stream (M4 EL2 AOPAudioService) & prepare MCA TX clocks */
    if (DevCtx->El2AopAudioMode) {
        ULONG txBit = (in.route == 1U) ? APPLE_EL2_AOP_AUD_BIT_COUT : APPLE_EL2_AOP_AUD_BIT_SPKR;
        if (!AppleAudio_SetEl2AopAudioStream(DevCtx, txBit, TRUE)) {
            AppleAudio_StopDiagDuplexLocked(DevCtx, NULL);
            out.status = APPLE_AUD_ERR_NOT_READY;
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            return;
        }
    }
    (void)apple_mca_prepare_tx(&DevCtx->Mca, txCluster);

    /* 2. Enable Speaker DSP + soft-start SN012776 amps (or CS42L84 PLL/DAC) BEFORE ADMAC! */
    apple_aud_status_t outSt = APPLE_AUD_OK;
    (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    if (in.route == 0U) {
        {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            (void)apple_speaker_dsp_set_master_gain(&DevCtx->SpeakerDsp, dspGainQ30);
            (void)apple_speaker_dsp_set_mute(&DevCtx->SpeakerDsp, (volPct == 0U));
            (void)apple_speaker_dsp_start_fade_in(&DevCtx->SpeakerDsp);
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        if (volPct > 0U) {
            outSt = AppleAudio_SpeakerSoftStart(DevCtx, targetDvc);
        }
    } else {
        DevCtx->HeadphoneCodec.target_vol = hpTargetVol;
        uint32_t hpBclk = DevCtx->Mca.clusters[MCA_CLUSTER_HEADPHONE].bclk_hz;
        outSt = apple_cs42l84_start_playback(&DevCtx->HeadphoneCodec, sampleRate, hpBclk);
    }
    KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);

    if (outSt != APPLE_AUD_OK) {
        uint32_t tripAfter = SPEAKER_TRIP_NONE;
        if (DevCtx->SpeakerDspReady) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            tripAfter = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        AppleAudio_StopDiagDuplexLocked(DevCtx, NULL);
        out.status          = (int32_t)outSt;
        out.dsp_fault_flags = tripAfter;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    /* 3. Configure & start ADMAC TX cyclic speaker/headphone ring + enable MCA TX SERDES */
    apple_aud_status_t txSt;
    KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
    if (DevCtx->AdmacInterrupt != NULL) {
        WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
    }
    txSt = apple_admac_configure_cyclic(
        &DevCtx->Admac,
        ADMAC_DIR_TX,
        txAdmacCh,
        (uint64_t)txPa.QuadPart,
        ringBytes,
        periodBytes,
        32U,
        txCh);
    if (txSt == APPLE_AUD_OK) {
        txSt = apple_admac_start(&DevCtx->Admac, ADMAC_DIR_TX, txAdmacCh);
    }
    if (DevCtx->AdmacInterrupt != NULL) {
        WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
    }
    KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

    if (txSt != APPLE_AUD_OK) {
        AppleAudio_StopDiagDuplexLocked(DevCtx, NULL);
        out.status = (int32_t)txSt;
        RtlCopyMemory(outBuf, &out, sizeof(out));
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
        return;
    }

    (void)apple_mca_enable_tx_serdes(&DevCtx->Mca, txCluster);

    /* 4. Power ON AOP mic (+0x30 = 1, verify bit 2 AOP_MIC_ACTIVE) & start ADMAC AOP RX */
    BOOLEAN aopReady = FALSE;
    if (DevCtx->AopAdmacReady && DevCtx->AopAdmacBar.Va != NULL) {
        BOOLEAN micPowered = AppleAudio_SetEl2AopMicPower(DevCtx, TRUE);
        if (!micPowered && DevCtx->El2CtrlValid && DevCtx->El2CtrlVa != NULL) {
            for (ULONG poll = 0U; poll < 10U; ++poll) {
                ULONG ctrl = READ_REGISTER_ULONG(
                    (PULONG)((PUCHAR)DevCtx->El2CtrlVa + APPLE_EL2_AOP_MIC_CTRL_OFF));
                if ((ctrl & (1U << 2)) != 0U) {
                    if (DevCtx->AopInterrupt != NULL) {
                        WdfInterruptAcquireLock(DevCtx->AopInterrupt);
                        DevCtx->AopMicPowered = TRUE;
                        WdfInterruptReleaseLock(DevCtx->AopInterrupt);
                    } else {
                        DevCtx->AopMicPowered = TRUE;
                    }
                    micPowered = TRUE;
                    break;
                }
                AppleAudio_DiagDelayMs(5U);
            }
        }
        if (micPowered && DevCtx->AopMicPowered) {
            apple_aud_status_t rxSt;
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            ULONG aopRxCh = apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile);
            rxSt = apple_admac_configure_aop_rx(
                &DevCtx->AdmacAop,
                aopRxCh,
                (uint64_t)rxPa.QuadPart,
                ringBytes,
                periodBytes);
            if (rxSt == APPLE_AUD_OK) {
                rxSt = apple_admac_start(&DevCtx->AdmacAop, ADMAC_DIR_RX, aopRxCh);
            }
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

            if (rxSt == APPLE_AUD_OK) {
                {
                    KIRQL capIrql;
                    KeAcquireSpinLock(&DevCtx->CaptureDspLock, &capIrql);
                    apple_aop_beamformer_reset(&DevCtx->AopBeamformer);
                    KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);
                }
                aopReady = TRUE;
                DevCtx->Duplex.RxActive         = TRUE;
                DevCtx->Duplex.RxChannels       = APPLE_AUDIO_MAX_DMIC_CH;
                DevCtx->Duplex.RxLastTotalBytes = 0ULL;
            } else {
                (void)AppleAudio_SetEl2AopMicPower(DevCtx, FALSE);
            }
        }
    }

    /* Read live SN012776 / TAS5770L PWR_CTRL[0..3] packed LE bytes for caller diagnostics */
    uint32_t ampPwrPacked = 0xFFFFFFFFU;
    if (DevCtx->SpeakerAmpsReady) {
        ampPwrPacked = 0U;
        (void)KeWaitForSingleObject(&DevCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        for (ULONG i = 0U; i < 4U; ++i) {
            uint8_t rev = 0U, pwr = 0xFFU;
            AppleAudio_SpeakerReadDiagBytes(DevCtx, i, &rev, &pwr);
            ampPwrPacked |= ((uint32_t)pwr) << (i * 8U);
        }
        KeReleaseMutex(&DevCtx->CodecStateMutex, FALSE);
    }

    uint32_t startTrip = SPEAKER_TRIP_NONE;
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        startTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }

    out.status          = APPLE_AUD_OK;
    out.aop_mic_ready   = aopReady ? 1U : 0U;
    out.tx_channels     = txCh;
    out.rx_channels     = DevCtx->Duplex.RxChannels;
    out.dsp_fault_flags = startTrip;
    out.amp_pwr_packed  = ampPwrPacked;

    RtlCopyMemory(outBuf, &out, sizeof(out));
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
}

static VOID AppleAudio_HandleDiagDuplexStep(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                            _In_ WDFREQUEST Request,
                                            _In_ size_t InputBufferLength,
                                            _In_ size_t OutputBufferLength) {
    if (InputBufferLength < sizeof(APPLE_AUDIO_DIAG_DUPLEX_STEP_IN) ||
        OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    PVOID inBuf = NULL;
    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_DUPLEX_STEP_IN), &inBuf, NULL);
    if (!NT_SUCCESS(status) || inBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT), &outBuf, NULL);
    if (!NT_SUCCESS(status) || outBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    /* NOTE: METHOD_BUFFERED aliases inBuf == outBuf (SystemBuffer).
     * We MUST finish reading ALL fields & tx_pcm_stereo[] from inPtr BEFORE writing
     * a single byte to outPtr! Neither struct is placed on the kernel stack.
     */
    const APPLE_AUDIO_DIAG_DUPLEX_STEP_IN *inPtr = (const APPLE_AUDIO_DIAG_DUPLEX_STEP_IN *)inBuf;
    PAPPLE_AUDIO_DIAG_DUPLEX_STEP_OUT outPtr     = (PAPPLE_AUDIO_DIAG_DUPLEX_STEP_OUT)outBuf;

    ULONG txFrames = inPtr->tx_frames;
    if (txFrames > APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES) {
        txFrames = APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES;
    }
    ULONG waitMs = inPtr->wait_ms;
    if (waitMs > APPLE_AUDIO_DIAG_DUPLEX_MAX_WAIT_MS) {
        waitMs = APPLE_AUDIO_DIAG_DUPLEX_MAX_WAIT_MS;
    }

    if (!DevCtx->Duplex.Active || DevCtx->Duplex.TxVa == NULL) {
        RtlZeroMemory(outPtr, sizeof(*outPtr));
        outPtr->status = APPLE_AUD_ERR_NOT_READY;
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*outPtr));
        return;
    }

    /* Fail-closed safety gate for speaker route */
    if (DevCtx->Duplex.Route == 0U) {
        uint32_t preTrip = SPEAKER_TRIP_NONE;
        if (DevCtx->SpeakerDspReady) {
            KIRQL dspIrql;
            KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
            preTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
            KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
        }
        if (preTrip != SPEAKER_TRIP_NONE || AppleAudio_SpeakerIsEmergencyMuted(DevCtx)) {
            RtlZeroMemory(outPtr, sizeof(*outPtr));
            outPtr->status          = APPLE_AUD_ERR_SAFETY_TRIP;
            outPtr->dsp_fault_flags = preTrip;
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*outPtr));
            return;
        }
    }

    /* 1. Convert tx_pcm_stereo -> Q31, process EVERY frame through real Q31 Speaker
     *    Protection DSP (`apple_dsp_process_block`), and write into cyclic TX DMA ring.
     */
    int32_t stereoChunk[64 * 2];
    int32_t spkChunk[64 * APPLE_AUDIO_MAX_SPEAKERS];
    int32_t peakWoofer = 0;
    int32_t peakTweeter = 0;
    ULONG writtenFrames = 0U;
    ULONG txCh          = DevCtx->Duplex.TxChannels;
    ULONG txFrameBytes  = txCh * (ULONG)sizeof(int32_t);
    ULONG txBufBytes    = DevCtx->Duplex.TxBufBytes;
    ULONG txWriteOff    = DevCtx->Duplex.TxWriteOffset;
    BOOLEAN safetyTripped = FALSE;

    while (writtenFrames < txFrames) {
        ULONG chunk = txFrames - writtenFrames;
        if (chunk > 64U) {
            chunk = 64U;
        }
        const int16_t *srcPcm = &inPtr->tx_pcm_stereo[writtenFrames * 2U];
        for (ULONG i = 0U; i < chunk * 2U; ++i) {
            stereoChunk[i] = (int32_t)((uint32_t)(int32_t)srcPcm[i] << 16);
        }

        const void *writeSrc = stereoChunk;
        if (DevCtx->Duplex.Route == 0U && DevCtx->SpeakerDspReady) {
            apple_aud_status_t dspSt;
            {
                KIRQL dspIrql;
                KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                dspSt = apple_dsp_process_block(
                    &DevCtx->SpeakerDsp, stereoChunk, spkChunk, chunk);
                apple_dsp_measure_speaker_peaks(
                    &DevCtx->SpeakerDsp, spkChunk, chunk, &peakWoofer, &peakTweeter);
                KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
            }
            if (DevCtx->El2AopAudioMode) {
                apple_audio_pack_m4_s24_in_32(spkChunk, chunk * txCh);
            }
            writeSrc = spkChunk;
            if (dspSt == APPLE_AUD_ERR_SAFETY_TRIP) {
                safetyTripped = TRUE;
            }
        }

        ULONG chunkBytes = chunk * txFrameBytes;
        ULONG firstPart = txBufBytes - txWriteOff;
        if (firstPart >= chunkBytes) {
            AppleAudio_WriteUncachedDma(
                (PUCHAR)DevCtx->Duplex.TxVa + txWriteOff, writeSrc, chunkBytes);
            txWriteOff += chunkBytes;
            if (txWriteOff >= txBufBytes) {
                txWriteOff = 0U;
            }
        } else {
            AppleAudio_WriteUncachedDma(
                (PUCHAR)DevCtx->Duplex.TxVa + txWriteOff, writeSrc, firstPart);
            AppleAudio_WriteUncachedDma(
                (PUCHAR)DevCtx->Duplex.TxVa,
                (const UCHAR *)writeSrc + firstPart,
                chunkBytes - firstPart);
            txWriteOff = chunkBytes - firstPart;
        }

        writtenFrames += chunk;
        if (safetyTripped) {
            break;
        }
    }

    DevCtx->Duplex.TxWriteOffset = txWriteOff;
    DevCtx->Duplex.TxWrittenTotalBytes += (ULONGLONG)writtenFrames * (ULONGLONG)txFrameBytes;
    DevCtx->Duplex.TotalTxFrames += (ULONGLONG)writtenFrames;
    AppleAudio_DmaFullBarrier();

    /* All reads from inPtr are now 100% complete! Safe to pace DMA & populate outPtr. */

    /* 2. Pace directly off REAL ADMAC TX hardware consumption so Windows' 15.6 ms timer
     *    granularity can NEVER cause ring underrun or overrun over 15+ seconds of music!
     *    Keep hardware buffered cushion around 4 periods (~85 ms in the 320 ms ring).
     */
    KIRQL oldIrql;
    ULONG elapsedMs = 0U;
    ULONG maxWaitCapMs = waitMs + 40U;
    ULONGLONG targetAheadBytes = (ULONGLONG)(4U * DevCtx->Duplex.TxPeriodBytes);
    do {
        /* Pump admac-sio TX descriptor ring & sample exact consumed byte position */
        ULONGLONG txConsumedBytes = 0ULL;
        BOOLEAN txRunningNow = FALSE;
        {
            uint32_t txm = 0U, rxm = 0U;
            uint64_t liveTotal = 0ULL;
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AdmacInterrupt);
            }
            (void)apple_admac_handle_irq(&DevCtx->Admac, &txm, &rxm);
            const apple_admac_chan_t *txc = &DevCtx->Admac.tx[DevCtx->Duplex.TxAdmacCh];
            if (txc->running &&
                apple_admac_get_total_bytes_live(&DevCtx->Admac, ADMAC_DIR_TX,
                                                 DevCtx->Duplex.TxAdmacCh, &liveTotal) == APPLE_AUD_OK) {
                txConsumedBytes = liveTotal;
                txRunningNow = TRUE;
            }
            if (DevCtx->AdmacInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AdmacInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        /* Pump admac-aop-audio RX descriptor ring */
        if (DevCtx->Duplex.RxActive && DevCtx->AopMicPowered) {
            uint32_t txm = 0U, rxm = 0U;
            KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptAcquireLock(DevCtx->AopInterrupt);
            }
            (void)apple_admac_handle_irq(&DevCtx->AdmacAop, &txm, &rxm);
            if (DevCtx->AopInterrupt != NULL) {
                WdfInterruptReleaseLock(DevCtx->AopInterrupt);
            }
            KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);
        }

        if (DevCtx->Duplex.Route == 0U) {
            uint32_t liveTrip = SPEAKER_TRIP_NONE;
            if (DevCtx->SpeakerDspReady) {
                KIRQL dspIrql;
                KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
                liveTrip = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
                KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
            }
            if (AppleAudio_SpeakerIsEmergencyMuted(DevCtx) || liveTrip != SPEAKER_TRIP_NONE) {
                safetyTripped = TRUE;
                break;
            }
        }

        /* Stop waiting as soon as ADMAC TX has drained down to our 4-period (~85ms) cushion */
        if (txRunningNow && txConsumedBytes > 0ULL &&
            DevCtx->Duplex.TxWrittenTotalBytes <= txConsumedBytes + targetAheadBytes) {
            break;
        }
        if (elapsedMs >= maxWaitCapMs) {
            break;
        }
        AppleAudio_DiagDelayMs(5U);
        elapsedMs += 5U;
    } while (TRUE);

    /* 3. Now safe to zero and fill outPtr (SystemBuffer) */
    RtlZeroMemory(outPtr, sizeof(*outPtr));

    /* 4. Read newly captured 3-ch FLOAT_LE frames from cyclic ADMAC AOP RX ring
     *    using exact monotonic byte delta & pure-integer IEEE-754 float32->PCM16 decode!
     */
    ULONG rxFramesRead = 0U;
    int32_t rxPeak     = 0;
    uint32_t rxNonzero = 0U;

    if (DevCtx->Duplex.RxActive && DevCtx->Duplex.RxVa != NULL && DevCtx->AopMicPowered) {
        ULONGLONG curTotalBytes = DevCtx->Duplex.RxLastTotalBytes;
        uint64_t liveTotal = 0ULL;

        KeAcquireSpinLock(&DevCtx->HardwareLock, &oldIrql);
        if (DevCtx->AopInterrupt != NULL) {
            WdfInterruptAcquireLock(DevCtx->AopInterrupt);
        }
        ULONG aopRxCh = apple_admac_aop_rx_ch_for_soc(DevCtx->SocProfile);
        const apple_admac_chan_t *ch = &DevCtx->AdmacAop.rx[aopRxCh];
        if (ch->running &&
            apple_admac_get_total_bytes_live(&DevCtx->AdmacAop,
                                             ADMAC_DIR_RX,
                                             aopRxCh,
                                             &liveTotal) == APPLE_AUD_OK) {
            curTotalBytes = liveTotal;
        }
        if (DevCtx->AopInterrupt != NULL) {
            WdfInterruptReleaseLock(DevCtx->AopInterrupt);
        }
        KeReleaseSpinLock(&DevCtx->HardwareLock, oldIrql);

        AppleAudio_DmaFullBarrier();

        ULONG rxFrameBytes = APPLE_AUDIO_MAX_DMIC_CH * (ULONG)sizeof(uint32_t); /* 12 B/frame */
        ULONG rxBufBytes   = DevCtx->Duplex.RxBufBytes;
        ULONGLONG lastBytes = DevCtx->Duplex.RxLastTotalBytes;

        if (curTotalBytes > lastBytes) {
            ULONGLONG deltaBytes = curTotalBytes - lastBytes;
            if (deltaBytes > (ULONGLONG)rxBufBytes) {
                /* Ring lapped: advance cursor to freshest full window aligned to frame size */
                ULONGLONG drop = deltaBytes - (ULONGLONG)rxBufBytes;
                drop = ((drop + (ULONGLONG)(rxFrameBytes - 1U)) / (ULONGLONG)rxFrameBytes) *
                       (ULONGLONG)rxFrameBytes;
                lastBytes += drop;
                deltaBytes = (curTotalBytes > lastBytes) ? (curTotalBytes - lastBytes) : 0ULL;
            }

            ULONG availFrames = (ULONG)(deltaBytes / (ULONGLONG)rxFrameBytes);
            if (availFrames > APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES) {
                availFrames = APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES;
            }

            if (availFrames > 0U) {
                ULONG copyBytes = availFrames * rxFrameBytes;
                uint32_t *stagedF32 = (uint32_t *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, (SIZE_T)copyBytes, APPLE_AUDIO_POOL_TAG);
                if (stagedF32 != NULL) {
                    ULONG readOff   = (ULONG)(lastBytes % (ULONGLONG)rxBufBytes);
                    ULONG firstPart = rxBufBytes - readOff;
                    if (firstPart >= copyBytes) {
                        AppleAudio_ReadUncachedDma(
                            stagedF32, (const UCHAR *)DevCtx->Duplex.RxVa + readOff, copyBytes);
                    } else {
                        AppleAudio_ReadUncachedDma(
                            stagedF32, (const UCHAR *)DevCtx->Duplex.RxVa + readOff, firstPart);
                        AppleAudio_ReadUncachedDma(
                            (PUCHAR)stagedF32 + firstPart,
                            DevCtx->Duplex.RxVa,
                            copyBytes - firstPart);
                    }

                    {
                        KIRQL capIrql;
                        KeAcquireSpinLock(&DevCtx->CaptureDspLock, &capIrql);
                        (void)apple_aop_beamformer_process_f32_to_pcm16(
                            &DevCtx->AopBeamformer,
                            stagedF32,
                            outPtr->rx_pcm_mono,
                            availFrames,
                            1U,
                            APPLE_DSP_Q24_ONE,
                            false);
                        KeReleaseSpinLock(&DevCtx->CaptureDspLock, capIrql);
                    }

                    apple_audio_mic_stats_t stats;
                    (void)apple_audio_compute_pcm16_stats(outPtr->rx_pcm_mono, availFrames, &stats);
                    rxFramesRead = availFrames;
                    rxPeak       = stats.peak_pcm16;
                    rxNonzero    = stats.nonzero_samples;

                    DevCtx->Duplex.RxLastTotalBytes = lastBytes + (ULONGLONG)copyBytes;
                    DevCtx->Duplex.TotalRxFrames   += (ULONGLONG)availFrames;

                    ExFreePoolWithTag(stagedF32, APPLE_AUDIO_POOL_TAG);
                }
            }
        }
    }

    uint32_t faultFlags = SPEAKER_TRIP_NONE;
    if (DevCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&DevCtx->SpeakerDspLock, &dspIrql);
        faultFlags = apple_speaker_dsp_get_trip_flags(&DevCtx->SpeakerDsp);
        KeReleaseSpinLock(&DevCtx->SpeakerDspLock, dspIrql);
    }

    outPtr->status            = (safetyTripped || faultFlags != SPEAKER_TRIP_NONE)
                                    ? APPLE_AUD_ERR_SAFETY_TRIP
                                    : APPLE_AUD_OK;
    outPtr->tx_frames_written = writtenFrames;
    outPtr->rx_frames_read    = rxFramesRead;
    outPtr->dsp_fault_flags   = faultFlags;
    outPtr->peak_q31_woofer   = peakWoofer;
    outPtr->peak_q31_tweeter  = peakTweeter;
    outPtr->rx_peak_pcm16     = rxPeak;
    outPtr->rx_nonzero        = rxNonzero;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*outPtr));
}

static VOID AppleAudio_HandleDiagDuplexStop(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                            _In_ WDFREQUEST Request,
                                            _In_ size_t OutputBufferLength) {
    if (OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    PVOID outBuf = NULL;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(
        Request, sizeof(APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT), &outBuf, NULL);
    if (!NT_SUCCESS(status) || outBuf == NULL) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT out;
    AppleAudio_StopDiagDuplexLocked(DevCtx, &out);

    RtlCopyMemory(outBuf, &out, sizeof(out));
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
}

static VOID AppleAudio_EvtDiagIoDeviceControl(_In_ WDFQUEUE Queue,
                                              _In_ WDFREQUEST Request,
                                              _In_ size_t OutputBufferLength,
                                              _In_ size_t InputBufferLength,
                                              _In_ ULONG IoControlCode) {
    UNREFERENCED_PARAMETER(Queue);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudio_AcquireDiagDevCtx();
    if (devCtx == NULL) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    (void)KeWaitForSingleObject(&devCtx->DiagMutex, Executive, KernelMode, FALSE, NULL);

    switch (IoControlCode) {
        case IOCTL_APPLE_AUDIO_DIAG_STATUS:
            AppleAudio_HandleDiagStatus(devCtx, Request, OutputBufferLength);
            break;
        case IOCTL_APPLE_AUDIO_DIAG_TEST_TONE:
            AppleAudio_HandleDiagTestTone(devCtx, Request, InputBufferLength, OutputBufferLength);
            break;
        case IOCTL_APPLE_AUDIO_DIAG_CAPTURE_MIC:
            AppleAudio_HandleDiagCaptureMic(devCtx, Request, InputBufferLength, OutputBufferLength);
            break;
        case IOCTL_APPLE_AUDIO_DIAG_DUPLEX_START:
            AppleAudio_HandleDiagDuplexStart(devCtx, Request, InputBufferLength, OutputBufferLength);
            break;
        case IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STEP:
            AppleAudio_HandleDiagDuplexStep(devCtx, Request, InputBufferLength, OutputBufferLength);
            break;
        case IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STOP:
            AppleAudio_HandleDiagDuplexStop(devCtx, Request, OutputBufferLength);
            break;
        case IOCTL_APPLE_AUDIO_DIAG_HDMI_HPD: {
            if (InputBufferLength < sizeof(APPLE_AUDIO_DIAG_HDMI_HPD_IN) ||
                OutputBufferLength < sizeof(APPLE_AUDIO_DIAG_HDMI_HPD_OUT)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                break;
            }
            PVOID inBuf = NULL, outBuf = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(
                Request, sizeof(APPLE_AUDIO_DIAG_HDMI_HPD_IN), &inBuf, NULL);
            if (!NT_SUCCESS(st) || inBuf == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_BUFFER_TOO_SMALL : st);
                break;
            }
            st = WdfRequestRetrieveOutputBuffer(
                Request, sizeof(APPLE_AUDIO_DIAG_HDMI_HPD_OUT), &outBuf, NULL);
            if (!NT_SUCCESS(st) || outBuf == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_BUFFER_TOO_SMALL : st);
                break;
            }
            APPLE_AUDIO_DIAG_HDMI_HPD_IN in;
            RtlCopyMemory(&in, inBuf, sizeof(in));
            ULONG eldLen = (in.eld_len > APPLE_HDMI_MAX_ELD_BYTES) ? APPLE_HDMI_MAX_ELD_BYTES : in.eld_len;
            AppleAudio_UpdateHdmiAudioPresence(
                devCtx, in.port_index, (in.connected != 0U) ? TRUE : FALSE, in.eld_bytes, eldLen);

            APPLE_AUDIO_DIAG_HDMI_HPD_OUT out;
            RtlZeroMemory(&out, sizeof(out));
            out.status            = APPLE_AUD_OK;
            out.connected         = devCtx->HdmiAudio.connected ? 1U : 0U;
            out.max_channels      = (uint8_t)devCtx->HdmiAudio.max_channels;
            out.sample_rate_mask  = (uint16_t)devCtx->HdmiAudio.sample_rate_mask;
            out.jack_change_count = devCtx->HdmiAudio.jack_change_count;
            RtlCopyMemory(out.audio_infoframe,
                          devCtx->HdmiAudio.audio_infoframe,
                          sizeof(out.audio_infoframe));
            RtlCopyMemory(outBuf, &out, sizeof(out));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(out));
            break;
        }
        default:
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            break;
    }

    KeReleaseMutex(&devCtx->DiagMutex, FALSE);
    AppleAudio_ReleaseDiagDevCtx(devCtx);
}

static NTSTATUS AppleAudio_CreateDiagControlDevice(_In_ WDFDRIVER Driver) {
    DECLARE_CONST_UNICODE_STRING(devName, APPLE_AUDIO_DIAG_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(symLink, APPLE_AUDIO_DIAG_SYMLINK);
    /* SDDL_DEVOBJ_SYS_ALL_ADM_ALL (SYSTEM + Administrators full access; no wdmsec.lib needed) */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");

    PWDFDEVICE_INIT ctrlInit = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (ctrlInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(ctrlInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(ctrlInit, WdfDeviceIoBuffered);

    NTSTATUS status = WdfDeviceInitAssignName(ctrlInit, &devName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(ctrlInit);
        return status;
    }

    WDFDEVICE ctrlDev = NULL;
    status = WdfDeviceCreate(&ctrlInit, WDF_NO_OBJECT_ATTRIBUTES, &ctrlDev);
    if (!NT_SUCCESS(status)) {
        if (ctrlInit != NULL) {
            WdfDeviceInitFree(ctrlInit);
        }
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(ctrlDev, &symLink);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDev);
        return status;
    }

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = AppleAudio_EvtDiagIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfIoQueueCreate(ctrlDev, &qCfg, &qAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDev);
        return status;
    }

    WdfControlFinishInitializing(ctrlDev);

    KIRQL oldIrql;
    KeAcquireSpinLock(&g_DiagLock, &oldIrql);
    if (g_DiagControlDevice == NULL) {
        g_DiagControlDevice = ctrlDev;
        ctrlDev = NULL;
    }
    KeReleaseSpinLock(&g_DiagLock, oldIrql);

    if (ctrlDev != NULL) {
        WdfObjectDelete(ctrlDev);
    }
    return STATUS_SUCCESS;
}

static VOID AppleAudio_DestroyDiagControlDevice(_In_opt_ PAPPLE_AUDIO_DEVICE_CONTEXT MatchCtx) {
    KIRQL oldIrql;
    BOOLEAN waitRundown = FALSE;
    WDFDEVICE ctrlToDelete = NULL;

    KeAcquireSpinLock(&g_DiagLock, &oldIrql);
    if (MatchCtx == NULL || g_DiagDevCtx == MatchCtx) {
        g_DiagDevCtx = NULL;
        if (g_DiagRundownActive) {
            waitRundown = TRUE;
            g_DiagRundownActive = FALSE;
        }
        if (g_DiagControlDevice != NULL) {
            ctrlToDelete = g_DiagControlDevice;
            g_DiagControlDevice = NULL;
        }
    }
    KeReleaseSpinLock(&g_DiagLock, oldIrql);

    if (waitRundown && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExWaitForRundownProtectionRelease(&g_DiagRundown);
    }
    if (ctrlToDelete != NULL) {
        WdfObjectDelete(ctrlToDelete);
    }
}

/* ==========================================================================
 * WDF PnP / Power Callbacks & DriverEntry
 * ========================================================================== */

static BOOLEAN AppleAudio_WcsContainsCi(_In_reads_(HayChars) const WCHAR *Haystack,
                                          _In_ ULONG HayChars,
                                          _In_ PCWSTR Needle) {
    if (Haystack == NULL || Needle == NULL || Needle[0] == L'\0') {
        return FALSE;
    }
    for (ULONG i = 0U; i < HayChars; ++i) {
        if (Haystack[i] == L'\0') {
            continue;
        }
        ULONG j = 0U;
        while (Needle[j] != L'\0' && (i + j) < HayChars && Haystack[i + j] != L'\0') {
            WCHAR a = Haystack[i + j];
            WCHAR b = Needle[j];
            if (a >= L'a' && a <= L'z') a = (WCHAR)(a - (L'a' - L'A'));
            if (b >= L'a' && b <= L'z') b = (WCHAR)(b - (L'a' - L'A'));
            if (a != b) {
                break;
            }
            j++;
        }
        if (Needle[j] == L'\0') {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN AppleAudio_DetectSocFromHardwareId(_In_ WDFDEVICE Device,
                                                  _Out_ apple_audio_soc_t *SocOut) {
    WCHAR hwIds[128];
    ULONG reqLen = 0U;

    if (Device == NULL || SocOut == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    RtlZeroMemory(hwIds, sizeof(hwIds));
    NTSTATUS st = WdfDeviceQueryProperty(
        Device,
        DevicePropertyHardwareID,
        sizeof(hwIds) - sizeof(WCHAR),
        hwIds,
        &reqLen);
    if (!NT_SUCCESS(st) && st != STATUS_BUFFER_TOO_SMALL) {
        return FALSE;
    }
    ULONG chars = sizeof(hwIds) / sizeof(hwIds[0]);
    if (AppleAudio_WcsContainsCi(hwIds, chars, L"APA06040") ||
        AppleAudio_WcsContainsCi(hwIds, chars, L"APPL6040_AUD")) {
        *SocOut = APPLE_SOC_T6040;
        return TRUE;
    }
    if (AppleAudio_WcsContainsCi(hwIds, chars, L"APA06041") ||
        AppleAudio_WcsContainsCi(hwIds, chars, L"APPL6041_AUD")) {
        *SocOut = APPLE_SOC_T6041_MAC16_5;
        return TRUE;
    }
    if (AppleAudio_WcsContainsCi(hwIds, chars, L"APA08132") ||
        AppleAudio_WcsContainsCi(hwIds, chars, L"APPL8132_AUD")) {
        *SocOut = AppleAudio_WcsContainsCi(hwIds, chars, L"J715")
                      ? APPLE_SOC_T8132_J715
                      : APPLE_SOC_T8132;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN AppleAudio_QueryRegStringAscii(_In_ WDFKEY Key,
                                              _In_ PCWSTR Name,
                                              _Out_writes_z_(OutCap) char *OutAscii,
                                              _In_ size_t OutCap) {
    UNICODE_STRING uName;
    UNICODE_STRING uVal;
    WCHAR wbuf[64];
    USHORT byteLen = 0U;

    if (OutAscii != NULL && OutCap > 0U) {
        OutAscii[0] = '\0';
    }
    if (Key == NULL || Name == NULL || OutAscii == NULL || OutCap < 2U) {
        return FALSE;
    }
    RtlZeroMemory(wbuf, sizeof(wbuf));
    RtlInitUnicodeString(&uName, Name);
    uVal.Buffer        = wbuf;
    uVal.Length        = 0U;
    uVal.MaximumLength = (USHORT)(sizeof(wbuf) - sizeof(WCHAR));
    if (!NT_SUCCESS(WdfRegistryQueryUnicodeString(Key, &uName, &byteLen, &uVal))) {
        return FALSE;
    }

    size_t wchars = (size_t)(uVal.Length / sizeof(WCHAR));
    if (wchars >= (sizeof(wbuf) / sizeof(WCHAR))) {
        wchars = (sizeof(wbuf) / sizeof(WCHAR)) - 1U;
    }
    if (wchars >= OutCap) {
        wchars = OutCap - 1U;
    }
    size_t i = 0U;
    for (; i < wchars; ++i) {
        WCHAR ch = wbuf[i];
        if (ch < 0x20 || ch > 0x7E) {
            break;
        }
        OutAscii[i] = (char)ch;
    }
    OutAscii[i] = '\0';
    return (OutAscii[0] != '\0') ? TRUE : FALSE;
}

static apple_audio_soc_t AppleAudio_ResolveT8132Profile(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx) {
    char product[64];
    char board[64];
    char sku[64];
    product[0] = '\0';
    board[0]   = '\0';
    sku[0]     = '\0';

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        DECLARE_CONST_UNICODE_STRING(
            uBiosPath,
            L"\\Registry\\Machine\\HARDWARE\\DESCRIPTION\\System\\BIOS");
        WDFKEY biosKey = NULL;
        if (NT_SUCCESS(WdfRegistryOpenKey(NULL,
                                          &uBiosPath,
                                          KEY_READ,
                                          WDF_NO_OBJECT_ATTRIBUTES,
                                          &biosKey)) &&
            biosKey != NULL) {
            (void)AppleAudio_QueryRegStringAscii(biosKey, L"SystemProductName", product, sizeof(product));
            (void)AppleAudio_QueryRegStringAscii(biosKey, L"BaseBoardProduct",  board,   sizeof(board));
            (void)AppleAudio_QueryRegStringAscii(biosKey, L"SystemSkuNumber",   sku,     sizeof(sku));
            WdfRegistryClose(biosKey);
        }
    }

    apple_audio_soc_t soc = apple_audio_select_t8132_profile(
        DevCtx->I2cConnectionCount, product, board, sku);
    if (soc == APPLE_SOC_T8132_J715) {
        return soc;
    }

    /* Fallback when DsdtT8132 exposes direct PASemi i2c1/i2c3 BARs (0x3AD014000 / 0x3AD01C000)
     * without SPB connections or SMBIOS model strings: read-only probe for 6-speaker Mac16,13. */
    if (DevCtx->I2cConnectionCount == 0U &&
        DevCtx->I2c1Bar.Va != NULL &&
        DevCtx->I2c3Bar.Va != NULL &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {
        apple_mmio_ops_t i2c1Mmio = { &DevCtx->I2c1Bar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        apple_mmio_ops_t i2c3Mmio = { &DevCtx->I2c3Bar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        (void)KeWaitForSingleObject(&DevCtx->I2cMutex, Executive, KernelMode, FALSE, NULL);
        bool isJ715 = apple_audio_probe_t8132_j715_direct_i2c(
            &i2c1Mmio, &i2c3Mmio, AppleAudio_DelayUs, DevCtx);
        KeReleaseMutex(&DevCtx->I2cMutex, FALSE);
        if (isJ715) {
            return APPLE_SOC_T8132_J715;
        }
    }

    return APPLE_SOC_T8132;
}

static NTSTATUS AppleAudio_PrepareHardwareLocked(_In_ WDFDEVICE Device,
                                                 _In_ WDFCMRESLIST ResourcesRaw,
                                                 _In_ WDFCMRESLIST ResourcesTranslated) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);

    AppleAudio_RecordStage(Device, 20U);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioFailStage", 0U);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioFailStatus", 0U);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioHwReady", 0U);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioAmpOk", 0U);

    devCtx->SpeakerDspReady     = FALSE;
    devCtx->SpeakerAmpsReady    = FALSE;
    devCtx->HeadphoneCodecReady = FALSE;
    devCtx->AopAdmacReady       = FALSE;
    devCtx->AopBasePowered      = FALSE;
    devCtx->AopMicPowered       = FALSE;
    devCtx->El2AopAudioMode     = FALSE;
    devCtx->El2AopAudioMask     = 0U;
    devCtx->iop_audio_mode      = FALSE;
    AppleAudio_CloseAllI2cTargets(devCtx);

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    /* Pre-scan for a known primary ADMAC PA so order-independent M4 ASC mailbox
     * classification works even if firmware lists an ASC slice before ADMAC. */
    uint64_t knownAdmacPa = 0ULL;
    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR scanDesc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (scanDesc != NULL && scanDesc->Type == CmResourceTypeMemory &&
            scanDesc->u.Memory.Length > 0U) {
            uint64_t scanPa = (uint64_t)scanDesc->u.Memory.Start.QuadPart;
            if (scanPa == APPLE_T8112_ADMAC_PA ||
                scanPa == APPLE_T8132_ADMAC_BASE_NS_PA ||
                scanPa == APPLE_T6041_ADMAC_BASE_NS_PA) {
                knownAdmacPa = scanPa;
                break;
            }
        }
    }

    ULONG memIndex = 0U;
    ULONG irqIndex = 0U;
    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDesc =
            WdfCmResourceListGetDescriptor(ResourcesRaw, i);
        if (desc == NULL || rawDesc == NULL) {
            continue;
        }

        if (desc->Type == CmResourceTypeMemory) {
            if (memIndex < 16U && desc->u.Memory.Length > 0U) {
                ULONGLONG pa = (ULONGLONG)desc->u.Memory.Start.QuadPart;
                ULONG mapLength = desc->u.Memory.Length;
                if (pa == APPLE_T8112_MCA_SWITCH_DMA_PA &&
                    mapLength < APPLE_T8112_MCA_SWITCH_DMA_SIZE) {
                    /* Live T8112 ADT /arm-io/mca-switch reg[1] is 0x238300000 size 0x30000
                     * (6 clusters x 0x8000) and EL2 hv.c already Stage-2 maps the full 0x30000
                     * aperture. Older DSDTs truncated BAR5 to 0x10000, silently dropping
                     * MCA_DMA_ADAPTER_A(2) @ +0x10000 (0x238310000) for CS42L84 headphones
                     * and causing ADMAC TX4 to drain at 2x speed/pitch! */
                    mapLength = APPLE_T8112_MCA_SWITCH_DMA_SIZE;
                }
                PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                          mapLength,
                                          PAGE_READWRITE | PAGE_NOCACHE);
                if (!va) {
                    AppleAudio_RecordFailure(Device, 20U, STATUS_INSUFFICIENT_RESOURCES);
                    AppleAudio_UnmapAllBars(devCtx);
                    AppleAudio_CloseAllI2cTargets(devCtx);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                uint32_t assignedMask = 0U;
                if (devCtx->AdmacBar.Va != NULL)     assignedMask |= (1U << APPLE_AUDIO_BAR_ADMAC);
                if (devCtx->McaBar.Va != NULL)       assignedMask |= (1U << APPLE_AUDIO_BAR_MCA);
                if (devCtx->I2c1Bar.Va != NULL)      assignedMask |= (1U << APPLE_AUDIO_BAR_I2C1);
                if (devCtx->I2c2Bar.Va != NULL)      assignedMask |= (1U << APPLE_AUDIO_BAR_I2C2);
                if (devCtx->I2c3Bar.Va != NULL)      assignedMask |= (1U << APPLE_AUDIO_BAR_I2C3);
                if (devCtx->AopAdmacBar.Va != NULL)  assignedMask |= (1U << APPLE_AUDIO_BAR_AOP_ADMAC);
                if (devCtx->McaSwitchBar.Va != NULL) assignedMask |= (1U << APPLE_AUDIO_BAR_MCA_SWITCH);
                if (devCtx->IopAscBar.Va != NULL)    assignedMask |= (1U << APPLE_AUDIO_BAR_IOP_ASC);

                uint64_t admacPa = (devCtx->AdmacBar.Va != NULL)
                                       ? (uint64_t)devCtx->AdmacBar.Pa.QuadPart
                                       : knownAdmacPa;
                apple_audio_bar_kind_t barKind = apple_audio_classify_mmio_bar(
                    (uint64_t)pa, (uint32_t)mapLength, (uint32_t)memIndex, admacPa, assignedMask);

                PAPPLE_MMIO_BAR targetBar = NULL;
                switch (barKind) {
                case APPLE_AUDIO_BAR_ADMAC:      targetBar = &devCtx->AdmacBar;     break;
                case APPLE_AUDIO_BAR_MCA:        targetBar = &devCtx->McaBar;       break;
                case APPLE_AUDIO_BAR_I2C1:       targetBar = &devCtx->I2c1Bar;      break;
                case APPLE_AUDIO_BAR_I2C2:       targetBar = &devCtx->I2c2Bar;      break;
                case APPLE_AUDIO_BAR_I2C3:       targetBar = &devCtx->I2c3Bar;      break;
                case APPLE_AUDIO_BAR_AOP_ADMAC:  targetBar = &devCtx->AopAdmacBar;  break;
                case APPLE_AUDIO_BAR_MCA_SWITCH: targetBar = &devCtx->McaSwitchBar; break;
                case APPLE_AUDIO_BAR_IOP_ASC:    targetBar = &devCtx->IopAscBar;    break;
                case APPLE_AUDIO_BAR_NONE:
                default:                         targetBar = NULL;                  break;
                }

                if (targetBar != NULL) {
                    targetBar->Va     = va;
                    targetBar->Pa     = desc->u.Memory.Start;
                    targetBar->Length = mapLength;
                } else {
                    MmUnmapIoSpace(va, mapLength);
                }
            }
            memIndex++;
        } else if (desc->Type == CmResourceTypeInterrupt) {
            if (irqIndex == 0U && devCtx->AdmacInterrupt == NULL) {
                WDF_INTERRUPT_CONFIG irqCfg;
                WDF_INTERRUPT_CONFIG_INIT(&irqCfg, AppleAudio_EvtInterruptIsr, AppleAudio_EvtInterruptDpc);
                irqCfg.InterruptRaw        = rawDesc;
                irqCfg.InterruptTranslated = desc;
                NTSTATUS irqSt = WdfInterruptCreate(
                    Device, &irqCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->AdmacInterrupt);
                if (!NT_SUCCESS(irqSt)) {
                    AppleAudio_RecordFailure(Device, 21U, irqSt);
                    AppleAudio_UnmapAllBars(devCtx);
                    AppleAudio_CloseAllI2cTargets(devCtx);
                    return irqSt;
                }
            } else if (irqIndex == 1U && devCtx->AopInterrupt == NULL) {
                /* Second WDFINTERRUPT: admac-aop-audio (IRQ 359) */
                WDF_INTERRUPT_CONFIG irqCfg;
                WDF_INTERRUPT_CONFIG_INIT(&irqCfg, AppleAudio_EvtAopInterruptIsr, AppleAudio_EvtAopInterruptDpc);
                irqCfg.InterruptRaw        = rawDesc;
                irqCfg.InterruptTranslated = desc;
                NTSTATUS irqSt = WdfInterruptCreate(
                    Device, &irqCfg, WDF_NO_OBJECT_ATTRIBUTES, &devCtx->AopInterrupt);
                if (!NT_SUCCESS(irqSt)) {
                    AppleAudio_RecordFailure(Device, 21U, irqSt);
                    AppleAudio_UnmapAllBars(devCtx);
                    AppleAudio_CloseAllI2cTargets(devCtx);
                    return irqSt;
                }
            }
            irqIndex++;
        } else if (desc->Type == CmResourceTypeConnection &&
                   desc->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
                   desc->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            if (devCtx->I2cConnectionCount < APPLE_AUDIO_MAX_I2C_TARGETS) {
                ULONG i2cIdx = devCtx->I2cConnectionCount++;
                devCtx->I2cConnectionIds[i2cIdx].LowPart  = desc->u.Connection.IdLowPart;
                devCtx->I2cConnectionIds[i2cIdx].HighPart = desc->u.Connection.IdHighPart;
            }
        }
    }

    /* Select SoC & board profile from ADMAC physical address + ACPI HWID before
     * checking McaBar vs M4 iop-audio-controller mode.
     *   - T8112 (0x238200000): requires McaBar; selects J413 (4-spk) or J415 (6-spk).
     *   - M4 (T8132 / T6040 / T6041): uses iop-audio-controller (admac-base-ns +
     *     admac-leap-ns) with NO AP mca-switch, so McaBar.Va == NULL is valid!
     */
    if ((ULONGLONG)devCtx->AdmacBar.Pa.QuadPart == APPLE_T8112_ADMAC_PA) {
        devCtx->SocProfile = apple_mca_select_t8112_board(
            (devCtx->I2cConnectionCount >= 7U) ? 6U : 4U);
    } else if ((ULONGLONG)devCtx->AdmacBar.Pa.QuadPart == APPLE_T8132_ADMAC_BASE_NS_PA) {
        apple_audio_soc_t hidSoc = APPLE_SOC_T8132;
        if (AppleAudio_DetectSocFromHardwareId(Device, &hidSoc) &&
            hidSoc == APPLE_SOC_T8132_J715) {
            devCtx->SocProfile = APPLE_SOC_T8132_J715;
        } else {
            devCtx->SocProfile = AppleAudio_ResolveT8132Profile(devCtx);
        }
    } else {
        apple_audio_soc_t hidSoc = APPLE_SOC_T6041_MAC16_5;
        if (AppleAudio_DetectSocFromHardwareId(Device, &hidSoc)) {
            if (hidSoc == APPLE_SOC_T8132) {
                devCtx->SocProfile = AppleAudio_ResolveT8132Profile(devCtx);
            } else {
                devCtx->SocProfile = hidSoc;
            }
        } else if (devCtx->I2cConnectionCount > 0U && devCtx->I2cConnectionCount <= 5U) {
            devCtx->SocProfile = APPLE_SOC_T8132;
        } else {
            devCtx->SocProfile = APPLE_SOC_T6041_MAC16_5;
        }
    }

    apple_audio_hal_attach_t attachInfo;
    if (apple_audio_hal_eval_attach(devCtx->SocProfile,
                                    (devCtx->AdmacBar.Va != NULL),
                                    (devCtx->McaBar.Va != NULL),
                                    (devCtx->AopAdmacBar.Va != NULL),
                                    &attachInfo) != APPLE_AUD_OK) {
        AppleAudio_RecordFailure(Device, 21U, STATUS_DEVICE_CONFIGURATION_ERROR);
        AppleAudio_UnmapAllBars(devCtx);
        AppleAudio_CloseAllI2cTargets(devCtx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    devCtx->iop_audio_mode = attachInfo.iop_audio_mode ? TRUE : FALSE;

    /* Map EL2 sensor/AOP control page (0xF4008000, 0x1000) once & validate magic 0x424C0000 */
    {
        PHYSICAL_ADDRESS el2Pa;
        el2Pa.QuadPart = (LONGLONG)APPLE_EL2_SENSOR_CTRL_PA;
        PVOID el2Va = MmMapIoSpaceEx(el2Pa, APPLE_EL2_SENSOR_CTRL_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (el2Va != NULL) {
            ULONG magic0 = READ_REGISTER_ULONG((PULONG)((PUCHAR)el2Va + 0x00U));
            ULONG magicC = READ_REGISTER_ULONG((PULONG)((PUCHAR)el2Va + 0x0CU));
            if ((magic0 & APPLE_EL2_SENSOR_MAGIC_MASK) == APPLE_EL2_SENSOR_MAGIC_VAL ||
                (magicC & APPLE_EL2_SENSOR_MAGIC_MASK) == APPLE_EL2_SENSOR_MAGIC_VAL) {
                devCtx->El2CtrlVa    = el2Va;
                devCtx->El2CtrlValid = TRUE;
                /* Ensure AOP mic starts cleanly idle */
                (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
            } else {
                MmUnmapIoSpace(el2Va, APPLE_EL2_SENSOR_CTRL_SIZE);
            }
        }
    }
    devCtx->SampleRateHz        = APPLE_AUDIO_DEFAULT_RATE;
    devCtx->ActiveRoute         = APPLE_ROUTE_SPEAKERS;
    devCtx->ActiveCaptureRoute  = APPLE_AUD_CAP_DMIC;
    devCtx->SafetyIdleTickCount = 0U;
    devCtx->AmpPollConsecErrors = 0U;
    if (devCtx->SpeakerVolMute.step_db_q16 == 0U) {
        AppleAudio_InitDefaultVolMuteStates(devCtx);
    }

    /* Create single device-scoped 64-bit DMA enabler (Apple Silicon RAM > 32 GiB) */
    NTSTATUS status = STATUS_SUCCESS;
    if (devCtx->DmaEnabler == NULL) {
        WDF_DMA_ENABLER_CONFIG dmaCfg;
        WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket64, 4U * 1024U * 1024U);
        status = WdfDmaEnablerCreate(Device, &dmaCfg,
                                     WDF_NO_OBJECT_ATTRIBUTES, &devCtx->DmaEnabler);
        if (!NT_SUCCESS(status)) {
            AppleAudio_RecordFailure(Device, 21U, status);
            AppleAudio_UnmapAllBars(devCtx);
            AppleAudio_CloseAllI2cTargets(devCtx);
            return status;
        }
    }
    AppleAudio_RecordStage(Device, 21U);

    apple_mmio_ops_t admacMmio = { &devCtx->AdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
    apple_mmio_ops_t mcaMmio   = { &devCtx->McaBar,   AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
    apple_i2c_ops_t  i2cOps    = {
        devCtx,
        AppleAudio_SpbReadReg,
        AppleAudio_SpbWriteReg,
        AppleAudio_DelayUs,
        AppleAudio_SpbReadReg16,
        AppleAudio_SpbWriteReg16
    };
    apple_audio_aop_cfg_t aopCfg = apple_audio_aop_cfg_for_soc(devCtx->SocProfile);

    if (devCtx->iop_audio_mode) {
        (void)apple_mca_init_iop_audio(&devCtx->Mca, devCtx->SocProfile);
        apple_aud_memzero(&devCtx->IopAudio, sizeof(devCtx->IopAudio));
        devCtx->IopAudioReady = FALSE;
        if (devCtx->IopAscBar.Va != NULL &&
            apple_audio_is_valid_iop_asc_bar((uint64_t)devCtx->IopAscBar.Pa.QuadPart,
                                             devCtx->IopAscBar.Length)) {
            if (devCtx->IopRingVa == NULL) {
                ULONG ringAllocSz = (ULONG)((sizeof(apple_iop_ipc_ring_t) + APPLE_AUDIO_PAGE_SIZE - 1U) &
                                            ~(APPLE_AUDIO_PAGE_SIZE - 1U));
                if (ringAllocSz < APPLE_AUDIO_PAGE_SIZE) {
                    ringAllocSz = APPLE_AUDIO_PAGE_SIZE;
                }
                (void)AppleAudio_AllocUncachedDmaBuffer(
                    ringAllocSz,
                    &devCtx->IopRingVa,
                    &devCtx->IopRingPa,
                    &devCtx->IopRingRawAlloc,
                    &devCtx->IopRingRawSize,
                    &devCtx->IopRingCacheType);
            }
            if (devCtx->IopRingVa != NULL) {
                apple_mmio_ops_t iopMmio = { &devCtx->IopAscBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
                apple_iop_mbox_ops_t mboxOps;
                if (apple_audio_iop_bind_asc_mmio(&devCtx->IopAscCtx,
                                                  &iopMmio,
                                                  AppleAudio_DelayUs,
                                                  devCtx,
                                                  &mboxOps) == APPLE_AUD_OK &&
                    apple_audio_iop_init(&devCtx->IopAudio,
                                         devCtx->SocProfile,
                                         &mboxOps,
                                         (apple_iop_ipc_ring_t *)devCtx->IopRingVa,
                                         (uint64_t)devCtx->IopRingPa.QuadPart) == APPLE_AUD_OK) {
                    devCtx->IopAudioReady = TRUE;
                }
            }
        }
        if (devCtx->IopAudioReady) {
            (void)apple_admac_init(&devCtx->Admac,
                                   devCtx->SocProfile,
                                   &admacMmio,
                                   apple_admac_sio_irq_index_for_soc(devCtx->SocProfile));
            if (devCtx->AopAdmacBar.Va != NULL) {
                apple_mmio_ops_t aopAdmacMmio = { &devCtx->AopAdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
                if (apple_admac_init(&devCtx->AdmacAop,
                                     devCtx->SocProfile,
                                     &aopAdmacMmio,
                                     aopCfg.aop_irq_idx) == APPLE_AUD_OK) {
                    devCtx->AopAdmacReady = TRUE;
                }
            }
            (void)apple_mca_bind_iop(&devCtx->Mca, &devCtx->IopAudio);
            (void)apple_mca_configure_speakers(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE);
            (void)apple_mca_configure_headphone(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, true);
            (void)apple_mca_configure_dmic(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, APPLE_AUDIO_MAX_DMIC_CH);
        } else if (devCtx->El2CtrlValid && devCtx->El2CtrlVa != NULL) {
            /* M4 EL2 AOPAudioService path (+0x5C/+0x60): AOP owns AUDIO_BASE_NS_A /
             * AUDIO_LEAP_NS_A PMGR + TDM/I2S clocks while Windows drives direct ADMAC DMA. */
            ULONG magicCaps = READ_REGISTER_ULONG((PULONG)((PUCHAR)devCtx->El2CtrlVa + 0x0CU));
            ULONG audStat = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)devCtx->El2CtrlVa + APPLE_EL2_AOP_AUDIO_STATUS_OFF));
            ULONG audRdy = audStat & 0x0FU;
            ULONG admacLive = (audStat >> 8) & 0x0FU;
            if ((magicCaps & APPLE_EL2_CAP_AOP_AUDIO) != 0U &&
                (admacLive & APPLE_EL2_AOP_ADMAC_BASE_LIVE) != 0U) {
                devCtx->El2AopAudioMode = TRUE;
                devCtx->El2AopAudioMask = READ_REGISTER_ULONG(
                    (PULONG)((PUCHAR)devCtx->El2CtrlVa + APPLE_EL2_AOP_AUDIO_CTRL_OFF)) & 0x0FU;
                (void)apple_mca_init_el2_aop_audio(&devCtx->Mca, devCtx->SocProfile);
                (void)apple_mca_configure_speakers(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE);
                (void)apple_mca_configure_headphone(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, true);
                (void)apple_mca_configure_dmic(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, APPLE_AUDIO_MAX_DMIC_CH);

                /* Power 'spkr' briefly to cleanly reset/initialize admac-base-ns, then gate idle */
                if (AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, TRUE)) {
                    (void)apple_admac_init(&devCtx->Admac,
                                           devCtx->SocProfile,
                                           &admacMmio,
                                           apple_admac_sio_irq_index_for_soc(devCtx->SocProfile));
                }
                (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BASE_MASK, FALSE);

                /* If admac-leap-ns is live and 'hpai' is attached, init built-in 3-mic ADMAC */
                if (devCtx->AopAdmacBar.Va != NULL &&
                    (admacLive & APPLE_EL2_AOP_ADMAC_LEAP_LIVE) != 0U &&
                    (audRdy & APPLE_EL2_AOP_AUD_BIT_HPAI) != 0U) {
                    if (AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_HPAI, TRUE)) {
                        apple_mmio_ops_t aopAdmacMmio = { &devCtx->AopAdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
                        if (apple_admac_init(&devCtx->AdmacAop,
                                             devCtx->SocProfile,
                                             &aopAdmacMmio,
                                             aopCfg.aop_irq_idx) == APPLE_AUD_OK) {
                            devCtx->AopAdmacReady = TRUE;
                        }
                    }
                    (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_HPAI, FALSE);
                }
            }
        }
    } else {
        (void)apple_admac_init(&devCtx->Admac,
                               devCtx->SocProfile,
                               &admacMmio,
                               apple_admac_sio_irq_index_for_soc(devCtx->SocProfile));
        /* Only probe/init admac-aop-audio (0x24A980000) while AOP 'hpai' is powered on!
         * On real M2 silicon, AOP ungates admac-aop-audio ONLY when 'hpai' is in pw1/pwrd;
         * touching 0x24A980000 while 'idle' raises an asynchronous data abort. */
        if (devCtx->AopAdmacBar.Va != NULL && apple_audio_soc_is_t8112(devCtx->SocProfile) && devCtx->El2CtrlValid) {
            ULONG aopCtrl = READ_REGISTER_ULONG(
                (PULONG)((PUCHAR)devCtx->El2CtrlVa + APPLE_EL2_AOP_MIC_CTRL_OFF));
            if ((aopCtrl & (1U << 1)) != 0U) { /* AOP_MIC_READY */
                if (AppleAudio_SetEl2AopMicPower(devCtx, TRUE)) {
                    apple_mmio_ops_t aopAdmacMmio = { &devCtx->AopAdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
                    if (apple_admac_init(&devCtx->AdmacAop,
                                         devCtx->SocProfile,
                                         &aopAdmacMmio,
                                         aopCfg.aop_irq_idx) == APPLE_AUD_OK) {
                        devCtx->AopAdmacReady = TRUE;
                    }
                }
                (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
            }
        } else if (devCtx->AopAdmacBar.Va != NULL && !apple_audio_soc_is_t8112(devCtx->SocProfile)) {
            apple_mmio_ops_t aopAdmacMmio = { &devCtx->AopAdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
            if (apple_admac_init(&devCtx->AdmacAop,
                                 devCtx->SocProfile,
                                 &aopAdmacMmio,
                                 aopCfg.aop_irq_idx) == APPLE_AUD_OK) {
                devCtx->AopAdmacReady = TRUE;
            }
        }
        (void)apple_mca_init(&devCtx->Mca, devCtx->SocProfile, &mcaMmio, 0U);
        if (devCtx->McaSwitchBar.Va != NULL) {
            /* Route MCA port switch writes to dedicated BAR5 (0x238300000) instead of OOB 0x18000 */
            apple_mmio_ops_t mcaSwitchMmio = { &devCtx->McaSwitchBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
            (void)apple_mca_set_switch_mmio(&devCtx->Mca, &mcaSwitchMmio);
        }
        (void)apple_mca_configure_speakers(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE);
        (void)apple_mca_configure_headphone(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, true);
        if (!apple_audio_soc_is_t8112(devCtx->SocProfile)) {
            /* On T8112 J413/J415, built-in 3-mic uses AOP (admac-aop-audio), while MCA Port 1 drives Right speakers! */
            (void)apple_mca_configure_dmic(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, 2U);
        }
    }
    (void)apple_aop_beamformer_init(&devCtx->AopBeamformer, devCtx->SampleRateHz);
    apple_hdmi_audio_init(&devCtx->HdmiAudio);

    /* Initialize MANDATORY Speaker Protection DSP wired to SN012776 emergency mute.
     * SAFETY INVARIANT: Boot strictly MUTED until BOTH DSP and speaker amps verify OK!
     */
    apple_aud_status_t dspSt = apple_speaker_dsp_init(&devCtx->SpeakerDsp,
                                                      devCtx->SocProfile,
                                                      devCtx->SampleRateHz,
                                                      AppleAudio_EmergencyMuteCallback,
                                                      devCtx);
    if (dspSt != APPLE_AUD_OK) {
        AppleAudio_RecordFailure(Device, 22U, STATUS_DEVICE_CONFIGURATION_ERROR);
        AppleAudio_UnmapAllBars(devCtx);
        AppleAudio_CloseAllI2cTargets(devCtx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    (void)apple_speaker_dsp_set_master_gain(
        &devCtx->SpeakerDsp,
        apple_audio_vol_effective_gain_q30(&devCtx->SpeakerVolMute));
    (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
    (void)apple_speaker_dsp_start_fade_in(&devCtx->SpeakerDsp);
    devCtx->SpeakerDspReady = TRUE;
    AppleAudio_RecordStage(Device, 22U);

    /* Enumerate and open all ACPI SPB I2C targets ([0]=CS42L84, [1..N]=SN012776 amps).
     * If ACPI SPB connections are absent but direct Apple PASemi I2C MMIO BARs (i2c1/i2c3)
     * were provided in AUD0 _CRS, fall back cleanly to direct PASemi I2C MMIO.
     */
    uint32_t openI2cMask = AppleAudio_OpenSpbI2cTargets(Device, devCtx);
    devCtx->DirectI2cActive = (openI2cMask == 0U &&
                               ((devCtx->I2c1Bar.Va != NULL && devCtx->I2c3Bar.Va != NULL) ||
                                devCtx->I2c2Bar.Va != NULL)) ? TRUE : FALSE;

    BOOLEAN speakersHaveTransport =
        ((devCtx->I2cTargetCount > 0U &&
          apple_audio_spb_speaker_targets_ready(devCtx->SocProfile, openI2cMask)) ||
         (devCtx->DirectI2cActive &&
          devCtx->I2c1Bar.Va != NULL &&
          devCtx->I2c3Bar.Va != NULL)) ? TRUE : FALSE;

    /* Bring up speaker amps (stay muted until soft-start).
     * NON-NEGOTIABLE SAFETY INVARIANT: If no I2C transport is ready OR ANY SN012776 /
     * TAS5770L amp fails probe/init, NEVER unmute speakers — keep SpeakerAmpsReady = FALSE
     * and emergency_muted = true!
     */
    devCtx->SpeakerAmpModel = APPLE_AMP_MODEL_SN012776;
    if (speakersHaveTransport) {
        if (!apple_audio_soc_is_t8112(devCtx->SocProfile)) {
            apple_amp_board_desc_t probeDescs[APPLE_AUDIO_MAX_SPEAKERS];
            uint32_t probeCnt = apple_mca_get_speaker_topology(
                devCtx->SocProfile, probeDescs, APPLE_AUDIO_MAX_SPEAKERS);
            uint8_t revProbe = 0U;
            if (probeCnt > 0U &&
                i2cOps.read_reg(i2cOps.ctx,
                                probeDescs[0].i2c_bus,
                                probeDescs[0].i2c_addr,
                                TAS5770L_REG_REV_ID,
                                &revProbe) == APPLE_AUD_OK &&
                (revProbe & 0xF0U) == 0x20U) {
                devCtx->SpeakerAmpModel = APPLE_AMP_MODEL_TAS5770L;
            }
        }

        if (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
            apple_aud_status_t ampSt = apple_tas5770l_init_array(
                &devCtx->Tas5770lAmps, devCtx->SocProfile, &i2cOps, devCtx->SampleRateHz);
            if (ampSt == APPLE_AUD_OK) {
                for (uint32_t i = 0U; i < devCtx->Tas5770lAmps.amp_count; ++i) {
                    uint8_t appliedGain = 0U;
                    (void)apple_tas5770l_set_gain_capped(
                        &devCtx->Tas5770lAmps,
                        i,
                        devCtx->Tas5770lAmps.amps[i].desc.max_gain_step,
                        &appliedGain);
                }
                devCtx->SpeakerAmpsReady = TRUE;
            } else {
                (void)apple_tas5770l_emergency_mute_all(&devCtx->Tas5770lAmps);
                devCtx->SpeakerAmpsReady = FALSE;
                devCtx->Tas5770lAmps.emergency_muted = true;
                devCtx->SpeakerAmps.emergency_muted = true;
            }
        } else {
            apple_aud_status_t ampSt = apple_sn012776_init_array(
                &devCtx->SpeakerAmps, devCtx->SocProfile, &i2cOps, devCtx->SampleRateHz);
            if (ampSt == APPLE_AUD_OK) {
                devCtx->SpeakerAmpsReady = TRUE;
            } else {
                devCtx->SpeakerAmpsReady = FALSE;
                devCtx->SpeakerAmps.emergency_muted = true;
            }
        }
    } else {
        (void)apple_sn012776_lock_unready_array(
            &devCtx->SpeakerAmps, devCtx->SocProfile, &i2cOps);
        (void)apple_tas5770l_lock_unready_array(
            &devCtx->Tas5770lAmps, devCtx->SocProfile, &i2cOps);
        devCtx->SpeakerAmpsReady = FALSE;
        devCtx->SpeakerAmps.emergency_muted = true;
        devCtx->Tas5770lAmps.emergency_muted = true;
    }

    /* Bring up Cirrus Logic CS42L84/CS42L83 3.5mm AUX headphone/headset codec independently
     * using 16-bit BE silicon addressing (falling back cleanly to 8-bit if needed).
     */
    if (apple_audio_spb_headphone_target_ready(openI2cMask) || devCtx->DirectI2cActive) {
        apple_aud_status_t hpSt = apple_cs42l84_init(
            &devCtx->HeadphoneCodec, devCtx->SocProfile, &i2cOps, devCtx->SampleRateHz);
        devCtx->HeadphoneCodecReady = (hpSt == APPLE_AUD_OK) ? TRUE : FALSE;
        if (devCtx->HeadphoneCodecReady) {
            devCtx->HeadphoneCodec.target_vol = AppleAudio_ReadHeadphoneVolCodeLocked(
                devCtx, devCtx->HeadphoneCodec.uses_16bit_regs ? TRUE : FALSE);
        }
    } else {
        apple_aud_memzero(&devCtx->HeadphoneCodec, sizeof(devCtx->HeadphoneCodec));
        devCtx->HeadphoneCodecReady = FALSE;
    }
    AppleAudio_WriteDiagRegUlong(Device, L"AudioAmpOk", devCtx->SpeakerAmpsReady ? 1U : 0U);
    AppleAudio_RecordStage(Device, 23U);

    /* Register ACX Speaker, 3.5mm Headphone & Capture circuits with Windows Audio subsystem */
    if (!devCtx->RenderCircuitAdded) {
        status = AcxDeviceAddCircuit(Device, devCtx->RenderCircuit);
        if (!NT_SUCCESS(status)) {
            AppleAudio_RecordFailure(Device, 24U, status);
            (void)AppleAudio_SpeakerShutdownAll(devCtx);
            (void)apple_cs42l84_shutdown(&devCtx->HeadphoneCodec);
            devCtx->SpeakerAmpsReady    = FALSE;
            devCtx->HeadphoneCodecReady = FALSE;
            AppleAudio_UnmapAllBars(devCtx);
            AppleAudio_CloseAllI2cTargets(devCtx);
            return status;
        }
        devCtx->RenderCircuitAdded = TRUE;
    }
    AppleAudio_RecordStage(Device, 24U);
    if (!devCtx->HeadphoneCircuitAdded && devCtx->HeadphoneCircuit != NULL) {
        status = AcxDeviceAddCircuit(Device, devCtx->HeadphoneCircuit);
        if (!NT_SUCCESS(status)) {
            AppleAudio_RecordFailure(Device, 25U, status);
            (void)AppleAudio_SpeakerShutdownAll(devCtx);
            (void)apple_cs42l84_shutdown(&devCtx->HeadphoneCodec);
            devCtx->SpeakerAmpsReady    = FALSE;
            devCtx->HeadphoneCodecReady = FALSE;
            AppleAudio_UnmapAllBars(devCtx);
            AppleAudio_CloseAllI2cTargets(devCtx);
            return status;
        }
        devCtx->HeadphoneCircuitAdded = TRUE;
    }
    AppleAudio_RecordStage(Device, 25U);
    if (!devCtx->CaptureCircuitAdded) {
        status = AcxDeviceAddCircuit(Device, devCtx->CaptureCircuit);
        if (!NT_SUCCESS(status)) {
            AppleAudio_RecordFailure(Device, 26U, status);
            (void)AppleAudio_SpeakerShutdownAll(devCtx);
            (void)apple_cs42l84_shutdown(&devCtx->HeadphoneCodec);
            devCtx->SpeakerAmpsReady    = FALSE;
            devCtx->HeadphoneCodecReady = FALSE;
            AppleAudio_UnmapAllBars(devCtx);
            AppleAudio_CloseAllI2cTargets(devCtx);
            return status;
        }
        devCtx->CaptureCircuitAdded = TRUE;
    }
    AppleAudio_RecordStage(Device, 26U);
    if (!devCtx->HdmiCircuitAdded && devCtx->HdmiCircuit != NULL) {
        status = AcxDeviceAddCircuit(Device, devCtx->HdmiCircuit);
        if (!NT_SUCCESS(status)) {
            AppleAudio_RecordFailure(Device, 27U, status);
            (void)AppleAudio_SpeakerShutdownAll(devCtx);
            (void)apple_cs42l84_shutdown(&devCtx->HeadphoneCodec);
            devCtx->SpeakerAmpsReady    = FALSE;
            devCtx->HeadphoneCodecReady = FALSE;
            AppleAudio_UnmapAllBars(devCtx);
            AppleAudio_CloseAllI2cTargets(devCtx);
            return status;
        }
        devCtx->HdmiCircuitAdded = TRUE;
    }

    /* Perform initial CS42L84 jack presence poll so headphones already plugged at boot
     * report real jack state to Windows AudioSrv immediately. */
    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    if (devCtx->HeadphoneCodecReady) {
        bool jackChanged = false;
        if (apple_cs42l84_poll_jack(&devCtx->HeadphoneCodec, &jackChanged) == APPLE_AUD_OK &&
            jackChanged) {
            apple_audio_route_t initOut =
                (devCtx->HeadphoneCodec.jack_state == CS42L84_JACK_NONE)
                    ? APPLE_ROUTE_SPEAKERS
                    : APPLE_ROUTE_HEADPHONE;
            apple_audio_capture_route_t initCap = AppleAudio_ResolveCaptureRoute(
                devCtx,
                (devCtx->HeadphoneCodec.jack_state == CS42L84_JACK_HEADSET)
                    ? APPLE_AUD_CAP_HEADSET_MIC
                    : APPLE_AUD_CAP_DMIC);
            AppleAudio_SwitchOutputRouteLocked(devCtx, initOut);
            AppleAudio_SwitchCaptureRouteLocked(devCtx, initCap);
        }
    }
    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);

    devCtx->HardwareReady = TRUE;
    AppleAudio_WriteDiagRegUlong(Device, L"AudioHwReady", 1U);
    AppleAudio_PublishDiagTelemetry(devCtx);
    AppleAudio_RecordStage(Device, 29U);
    InterlockedExchange(&devCtx->WatchdogEnabled, 1);
    WdfTimerStart(devCtx->SafetyWatchdogTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_AUDIO_SAFETY_POLL_IDLE_MS));
    return STATUS_SUCCESS;
}

NTSTATUS AppleAudio_EvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                                             _In_ WDFCMRESLIST ResourcesRaw,
                                             _In_ WDFCMRESLIST ResourcesTranslated) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);
    (void)KeWaitForSingleObject(&devCtx->DiagMutex, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = AppleAudio_PrepareHardwareLocked(Device, ResourcesRaw, ResourcesTranslated);
    KeReleaseMutex(&devCtx->DiagMutex, FALSE);
    return status;
}

NTSTATUS AppleAudio_EvtDeviceReleaseHardware(_In_ WDFDEVICE Device,
                                             _In_ WDFCMRESLIST ResourcesTranslated) {
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);

    (void)KeWaitForSingleObject(&devCtx->DiagMutex, Executive, KernelMode, FALSE, NULL);

    if (devCtx->AdmacInterrupt != NULL) {
        WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
        devCtx->HardwareReady = FALSE;
        WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
    } else {
        devCtx->HardwareReady = FALSE;
    }
    if (devCtx->AopInterrupt != NULL) {
        WdfInterruptAcquireLock(devCtx->AopInterrupt);
        devCtx->AopAdmacReady = FALSE;
        WdfInterruptReleaseLock(devCtx->AopInterrupt);
    } else {
        devCtx->AopAdmacReady = FALSE;
    }
    InterlockedExchange(&devCtx->WatchdogEnabled, 0);
    if (devCtx->SafetyWatchdogTimer) {
        WdfTimerStop(devCtx->SafetyWatchdogTimer, TRUE);
    }
    if (devCtx->EmergencyMuteWorkItem) {
        WdfWorkItemFlush(devCtx->EmergencyMuteWorkItem);
    }

    /* Tear down any active WinPE diagnostic duplex session before releasing hardware */
    if (devCtx->Duplex.Active) {
        AppleAudio_StopDiagDuplexLocked(devCtx, NULL);
    }

    /* Hardware-safety invariant: ALWAYS gracefully ramp & shut down amps, codec,
     * MCA TDM clocks, AOP mic power, and BOTH ADMAC controllers on teardown!
     */
    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    }
    (void)AppleAudio_SpeakerShutdownAll(devCtx);
    (void)apple_cs42l84_shutdown(&devCtx->HeadphoneCodec);
    (void)apple_mca_shutdown(&devCtx->Mca);
    if (!devCtx->El2AopAudioMode || devCtx->AopBasePowered) {
        (void)apple_admac_shutdown(&devCtx->Admac);
    } else {
        AppleAudio_ClearAllAdmacSwStateLocked(&devCtx->Admac);
    }
    if (devCtx->AopAdmacBar.Va != NULL && devCtx->AopMicPowered) {
        (void)apple_admac_shutdown(&devCtx->AdmacAop);
    } else {
        AppleAudio_ClearAllAdmacSwStateLocked(&devCtx->AdmacAop);
    }
    if (devCtx->El2AopAudioMode) {
        (void)AppleAudio_SetEl2AopAudioStream(devCtx, 0x0FU, FALSE);
    } else {
        (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
    }
    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);

    if (devCtx->IopRingRawAlloc != NULL) {
        AppleAudio_FreeUncachedDmaBuffer(
            devCtx->IopRingRawAlloc, devCtx->IopRingRawSize, devCtx->IopRingCacheType);
        devCtx->IopRingRawAlloc = NULL;
        devCtx->IopRingRawSize  = 0U;
        devCtx->IopRingVa       = NULL;
        devCtx->IopRingPa.QuadPart = 0;
    }
    devCtx->IopAudioReady       = FALSE;

    devCtx->SpeakerAmpsReady    = FALSE;
    devCtx->HeadphoneCodecReady = FALSE;
    devCtx->SpeakerDspReady     = FALSE;
    AppleAudio_WriteDiagRegUlong(Device, L"AudioAmpOk", 0U);
    AppleAudio_WriteDiagRegUlong(Device, L"AudioHwReady", 0U);

    AppleAudio_CloseAllI2cTargets(devCtx);
    AppleAudio_UnmapAllBars(devCtx);
    KeReleaseMutex(&devCtx->DiagMutex, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAudio_EvtDeviceD0Entry(_In_ WDFDEVICE Device,
                                     _In_ WDF_POWER_DEVICE_STATE PreviousState) {
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);

    AppleAudio_RecordStage(Device, 30U);
    (void)KeWaitForSingleObject(&devCtx->DiagMutex, Executive, KernelMode, FALSE, NULL);

    if (PreviousState != WdfPowerDeviceD3Final && devCtx->HardwareReady) {
        (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
        devCtx->AmpPollConsecErrors = 0U;

        if (devCtx->iop_audio_mode &&
            devCtx->IopAscBar.Va != NULL &&
            apple_audio_is_valid_iop_asc_bar((uint64_t)devCtx->IopAscBar.Pa.QuadPart,
                                             devCtx->IopAscBar.Length) &&
            devCtx->IopRingVa != NULL) {
            apple_mmio_ops_t iopMmio = { &devCtx->IopAscBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
            apple_iop_mbox_ops_t mboxOps;
            devCtx->IopAudioReady = FALSE;
            if (apple_audio_iop_bind_asc_mmio(&devCtx->IopAscCtx,
                                              &iopMmio,
                                              AppleAudio_DelayUs,
                                              devCtx,
                                              &mboxOps) == APPLE_AUD_OK &&
                apple_audio_iop_init(&devCtx->IopAudio,
                                     devCtx->SocProfile,
                                     &mboxOps,
                                     (apple_iop_ipc_ring_t *)devCtx->IopRingVa,
                                     (uint64_t)devCtx->IopRingPa.QuadPart) == APPLE_AUD_OK) {
                devCtx->IopAudioReady = TRUE;
            }
            (void)apple_mca_bind_iop(&devCtx->Mca, &devCtx->IopAudio);
        }

        /* Re-initialize ADMAC & AdmacAop hardware after D3/S0ix sleep so SRAM
         * carveouts, bus widths, and IRQ routing are restored before any stream runs. */
        apple_mmio_ops_t admacMmio = { &devCtx->AdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32 };
        apple_audio_aop_cfg_t aopCfg = apple_audio_aop_cfg_for_soc(devCtx->SocProfile);
        if (devCtx->El2AopAudioMode) {
            if (devCtx->AdmacBar.Va != NULL &&
                AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_SPKR, TRUE)) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
                if (devCtx->AdmacInterrupt != NULL) {
                    WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
                }
                (void)apple_admac_init(&devCtx->Admac,
                                       devCtx->SocProfile,
                                       &admacMmio,
                                       apple_admac_sio_irq_index_for_soc(devCtx->SocProfile));
                if (devCtx->AdmacInterrupt != NULL) {
                    WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
                }
                KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
            }
            (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BASE_MASK, FALSE);

            if (devCtx->AopAdmacReady && devCtx->AopAdmacBar.Va != NULL) {
                if (AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_HPAI, TRUE)) {
                    apple_mmio_ops_t aopAdmacMmio = {
                        &devCtx->AopAdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32
                    };
                    KIRQL oldIrql;
                    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
                    if (devCtx->AopInterrupt != NULL) {
                        WdfInterruptAcquireLock(devCtx->AopInterrupt);
                    }
                    (void)apple_admac_init(&devCtx->AdmacAop,
                                           devCtx->SocProfile,
                                           &aopAdmacMmio,
                                           aopCfg.aop_irq_idx);
                    if (devCtx->AopInterrupt != NULL) {
                        WdfInterruptReleaseLock(devCtx->AopInterrupt);
                    }
                    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
                }
                (void)AppleAudio_SetEl2AopAudioStream(devCtx, APPLE_EL2_AOP_AUD_BIT_HPAI, FALSE);
            }
        } else if (!devCtx->iop_audio_mode || devCtx->IopAudioReady) {
            if (devCtx->AdmacBar.Va != NULL) {
                KIRQL oldIrql;
                KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
                if (devCtx->AdmacInterrupt != NULL) {
                    WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
                }
                (void)apple_admac_init(&devCtx->Admac,
                                       devCtx->SocProfile,
                                       &admacMmio,
                                       apple_admac_sio_irq_index_for_soc(devCtx->SocProfile));
                if (devCtx->AdmacInterrupt != NULL) {
                    WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
                }
                KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
            }
            if (devCtx->AopAdmacReady && devCtx->AopAdmacBar.Va != NULL) {
                apple_mmio_ops_t aopAdmacMmio = {
                    &devCtx->AopAdmacBar, AppleAudio_MmioRead32, AppleAudio_MmioWrite32
                };
                if (!devCtx->iop_audio_mode && apple_audio_soc_is_t8112(devCtx->SocProfile) && devCtx->El2CtrlValid) {
                    if (AppleAudio_SetEl2AopMicPower(devCtx, TRUE)) {
                        KIRQL oldIrql;
                        KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
                        if (devCtx->AopInterrupt != NULL) {
                            WdfInterruptAcquireLock(devCtx->AopInterrupt);
                        }
                        (void)apple_admac_init(&devCtx->AdmacAop,
                                               devCtx->SocProfile,
                                               &aopAdmacMmio,
                                               aopCfg.aop_irq_idx);
                        if (devCtx->AopInterrupt != NULL) {
                            WdfInterruptReleaseLock(devCtx->AopInterrupt);
                        }
                        KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
                    }
                    (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
                } else {
                    KIRQL oldIrql;
                    KeAcquireSpinLock(&devCtx->HardwareLock, &oldIrql);
                    if (devCtx->AopInterrupt != NULL) {
                        WdfInterruptAcquireLock(devCtx->AopInterrupt);
                    }
                    (void)apple_admac_init(&devCtx->AdmacAop,
                                           devCtx->SocProfile,
                                           &aopAdmacMmio,
                                           aopCfg.aop_irq_idx);
                    if (devCtx->AopInterrupt != NULL) {
                        WdfInterruptReleaseLock(devCtx->AopInterrupt);
                    }
                    KeReleaseSpinLock(&devCtx->HardwareLock, oldIrql);
                }
            }
        }

        /* Re-apply MCA TDM/I2S or M4 IOP configuration after exiting D3 sleep */
        if (!devCtx->iop_audio_mode || devCtx->IopAudioReady || devCtx->El2AopAudioMode) {
            (void)apple_mca_configure_speakers(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE);
            (void)apple_mca_configure_headphone(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, true);
            if (devCtx->iop_audio_mode) {
                (void)apple_mca_configure_dmic(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, APPLE_AUDIO_MAX_DMIC_CH);
            }
        }
        if (!devCtx->iop_audio_mode && !apple_audio_soc_is_t8112(devCtx->SocProfile)) {
            (void)apple_mca_configure_dmic(&devCtx->Mca, MCA_RATE_48000, MCA_FMT_S32_LE, 2U);
        }

        /* Re-initialize SN012776 / TAS5770L smart speaker amps & hardware gain caps after
         * D3/S0ix wake (preserving emergency_muted latch if previously tripped!). */
        if (devCtx->SpeakerAmpsReady) {
            bool wasEmergencyMuted = AppleAudio_SpeakerIsEmergencyMuted(devCtx) ? true : false;
            if (devCtx->SpeakerAmpModel == APPLE_AMP_MODEL_TAS5770L) {
                apple_i2c_ops_t savedAmpI2c = devCtx->Tas5770lAmps.i2c;
                if (apple_tas5770l_init_array(&devCtx->Tas5770lAmps,
                                              devCtx->SocProfile,
                                              &savedAmpI2c,
                                              devCtx->SampleRateHz) == APPLE_AUD_OK) {
                    for (uint32_t i = 0U; i < devCtx->Tas5770lAmps.amp_count; ++i) {
                        uint8_t appliedGain = 0U;
                        (void)apple_tas5770l_set_gain_capped(
                            &devCtx->Tas5770lAmps,
                            i,
                            devCtx->Tas5770lAmps.amps[i].desc.max_gain_step,
                            &appliedGain);
                        if (wasEmergencyMuted) {
                            devCtx->Tas5770lAmps.amps[i].emergency_latched = true;
                        }
                    }
                    if (wasEmergencyMuted) {
                        devCtx->Tas5770lAmps.emergency_muted = true;
                        devCtx->SpeakerAmps.emergency_muted  = true;
                    }
                } else {
                    (void)apple_tas5770l_emergency_mute_all(&devCtx->Tas5770lAmps);
                    devCtx->SpeakerAmpsReady             = FALSE;
                    devCtx->Tas5770lAmps.emergency_muted = true;
                    devCtx->SpeakerAmps.emergency_muted  = true;
                }
            } else {
                apple_i2c_ops_t savedAmpI2c = devCtx->SpeakerAmps.i2c;
                if (apple_sn012776_init_array(&devCtx->SpeakerAmps,
                                              devCtx->SocProfile,
                                              &savedAmpI2c,
                                              devCtx->SampleRateHz) == APPLE_AUD_OK) {
                    for (uint32_t i = 0U; i < devCtx->SpeakerAmps.amp_count; ++i) {
                        uint8_t appliedGain = 0U;
                        (void)apple_sn012776_set_gain_capped(
                            &devCtx->SpeakerAmps,
                            i,
                            devCtx->SpeakerAmps.amps[i].desc.max_gain_step,
                            &appliedGain);
                        if (wasEmergencyMuted) {
                            devCtx->SpeakerAmps.amps[i].emergency_latched = true;
                        }
                    }
                    if (wasEmergencyMuted) {
                        devCtx->SpeakerAmps.emergency_muted = true;
                    }
                } else {
                    devCtx->SpeakerAmpsReady            = FALSE;
                    devCtx->SpeakerAmps.emergency_muted = true;
                }
            }
            AppleAudio_WriteDiagRegUlong(Device, L"AudioAmpOk", devCtx->SpeakerAmpsReady ? 1U : 0U);
        }

        /* Re-enable CS42L84 TR_SENSE plug detect after D3 wake & resync jack state */
        if (devCtx->HeadphoneCodecReady) {
            apple_i2c_ops_t savedI2c = devCtx->HeadphoneCodec.i2c;
            apple_cs42l84_jack_state_t prevJack = devCtx->HeadphoneCodec.jack_state;
            if (apple_cs42l84_init(&devCtx->HeadphoneCodec,
                                   devCtx->SocProfile,
                                   &savedI2c,
                                   devCtx->SampleRateHz) == APPLE_AUD_OK) {
                devCtx->HeadphoneCodec.target_vol = AppleAudio_ReadHeadphoneVolCodeLocked(
                    devCtx, devCtx->HeadphoneCodec.uses_16bit_regs ? TRUE : FALSE);
                devCtx->ActiveRoute = APPLE_ROUTE_SPEAKERS;
                devCtx->ActiveCaptureRoute = APPLE_AUD_CAP_DMIC;
                bool jackChanged = false;
                if (apple_cs42l84_poll_jack(&devCtx->HeadphoneCodec, &jackChanged) == APPLE_AUD_OK &&
                    jackChanged) {
                    apple_audio_route_t wakeOut =
                        (devCtx->HeadphoneCodec.jack_state == CS42L84_JACK_NONE)
                            ? APPLE_ROUTE_SPEAKERS
                            : APPLE_ROUTE_HEADPHONE;
                    apple_audio_capture_route_t wakeCap = AppleAudio_ResolveCaptureRoute(
                        devCtx,
                        (devCtx->HeadphoneCodec.jack_state == CS42L84_JACK_HEADSET)
                            ? APPLE_AUD_CAP_HEADSET_MIC
                            : APPLE_AUD_CAP_DMIC);
                    AppleAudio_SwitchOutputRouteLocked(devCtx, wakeOut);
                    AppleAudio_SwitchCaptureRouteLocked(devCtx, wakeCap);
                } else if (prevJack != CS42L84_JACK_NONE && devCtx->HeadphoneJack != NULL) {
                    AcxJackChangeStateNotification(devCtx->HeadphoneJack);
                }
            }
        }
        KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
    }

    /* Keep SN012776 speaker amps cleanly in MUTE (0x01) while idle (no active MCA BCLK)
     * so TAS2764 never encounters an idle TDM CLK_ERR auto-shutdown (0x02). Amps soft-start
     * in EvtStreamRun / DiagTestTone / DiagDuplexStart AFTER apple_mca_start_tx() starts BCLK!
     */
    if (devCtx->HardwareReady && devCtx->SpeakerDspReady) {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    }

    if (devCtx->HardwareReady && devCtx->SafetyWatchdogTimer) {
        InterlockedExchange(&devCtx->WatchdogEnabled, 1);
        WdfTimerStart(devCtx->SafetyWatchdogTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_AUDIO_SAFETY_POLL_IDLE_MS));
    }

    KeReleaseMutex(&devCtx->DiagMutex, FALSE);
    AppleAudio_RecordStage(Device, 39U);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAudio_EvtDeviceD0Exit(_In_ WDFDEVICE Device,
                                    _In_ WDF_POWER_DEVICE_STATE TargetState) {
    UNREFERENCED_PARAMETER(TargetState);
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(Device);

    (void)KeWaitForSingleObject(&devCtx->DiagMutex, Executive, KernelMode, FALSE, NULL);

    /* Disarm & stop one-shot watchdog and drain emergency work item BEFORE powering down HW */
    InterlockedExchange(&devCtx->WatchdogEnabled, 0);
    if (devCtx->SafetyWatchdogTimer) {
        WdfTimerStop(devCtx->SafetyWatchdogTimer, TRUE);
    }
    if (devCtx->EmergencyMuteWorkItem) {
        WdfWorkItemFlush(devCtx->EmergencyMuteWorkItem);
    }

    /* Tear down any active WinPE diagnostic duplex session cleanly before D0 exit */
    if (devCtx->Duplex.Active) {
        AppleAudio_StopDiagDuplexLocked(devCtx, NULL);
    }

    /* Smoothly mute & cleanly shut down speaker amps, headphone codec, MCA TDM
     * clocks, AOP mic power, and ADMAC DMA rings before entering low-power state.
     */
    (void)KeWaitForSingleObject(&devCtx->CodecStateMutex, Executive, KernelMode, FALSE, NULL);
    {
        KIRQL dspIrql;
        KeAcquireSpinLock(&devCtx->SpeakerDspLock, &dspIrql);
        (void)apple_speaker_dsp_set_mute(&devCtx->SpeakerDsp, true);
        KeReleaseSpinLock(&devCtx->SpeakerDspLock, dspIrql);
    }
    (void)AppleAudio_SpeakerShutdownAll(devCtx);
    (void)apple_cs42l84_shutdown(&devCtx->HeadphoneCodec);
    (void)apple_mca_shutdown(&devCtx->Mca);
    if (!devCtx->El2AopAudioMode || devCtx->AopBasePowered) {
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
            (void)apple_admac_shutdown(&devCtx->Admac);
            WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
        } else {
            (void)apple_admac_shutdown(&devCtx->Admac);
        }
    } else {
        if (devCtx->AdmacInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AdmacInterrupt);
            AppleAudio_ClearAllAdmacSwStateLocked(&devCtx->Admac);
            WdfInterruptReleaseLock(devCtx->AdmacInterrupt);
        } else {
            AppleAudio_ClearAllAdmacSwStateLocked(&devCtx->Admac);
        }
    }
    if (devCtx->AopAdmacReady && devCtx->AopMicPowered) {
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AopInterrupt);
            (void)apple_admac_shutdown(&devCtx->AdmacAop);
            WdfInterruptReleaseLock(devCtx->AopInterrupt);
        } else {
            (void)apple_admac_shutdown(&devCtx->AdmacAop);
        }
    } else {
        if (devCtx->AopInterrupt != NULL) {
            WdfInterruptAcquireLock(devCtx->AopInterrupt);
            AppleAudio_ClearAllAdmacSwStateLocked(&devCtx->AdmacAop);
            WdfInterruptReleaseLock(devCtx->AopInterrupt);
        } else {
            AppleAudio_ClearAllAdmacSwStateLocked(&devCtx->AdmacAop);
        }
    }
    if (devCtx->El2AopAudioMode) {
        (void)AppleAudio_SetEl2AopAudioStream(devCtx, 0x0FU, FALSE);
    } else {
        (void)AppleAudio_SetEl2AopMicPower(devCtx, FALSE);
    }
    KeReleaseMutex(&devCtx->CodecStateMutex, FALSE);
    KeReleaseMutex(&devCtx->DiagMutex, FALSE);
    return STATUS_SUCCESS;
}

VOID AppleAudio_EvtDeviceCleanup(_In_ WDFOBJECT Object) {
    WDFDEVICE device = (WDFDEVICE)Object;
    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);
    AppleAudio_DestroyDiagControlDevice(devCtx);
}

VOID AppleAudio_EvtDriverUnload(_In_ WDFDRIVER Driver) {
    UNREFERENCED_PARAMETER(Driver);
    AppleAudio_DestroyDiagControlDevice(NULL);
}

NTSTATUS AppleAudio_EvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit) {
    ACX_DEVICEINIT_CONFIG devInitCfg;
    ACX_DEVICEINIT_CONFIG_INIT(&devInitCfg);
    NTSTATUS status = AcxDeviceInitInitialize(DeviceInit, &devInitCfg);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS pnpCbs;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCbs);
    pnpCbs.EvtDevicePrepareHardware = AppleAudio_EvtDevicePrepareHardware;
    pnpCbs.EvtDeviceReleaseHardware = AppleAudio_EvtDeviceReleaseHardware;
    pnpCbs.EvtDeviceD0Entry         = AppleAudio_EvtDeviceD0Entry;
    pnpCbs.EvtDeviceD0Exit          = AppleAudio_EvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCbs);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_AUDIO_DEVICE_CONTEXT);
    attrs.EvtCleanupCallback = AppleAudio_EvtDeviceCleanup;

    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PAPPLE_AUDIO_DEVICE_CONTEXT devCtx = AppleAudioGetDeviceContext(device);
    devCtx->Device = device;
    KeInitializeSpinLock(&devCtx->HardwareLock);
    KeInitializeSpinLock(&devCtx->SpeakerDspLock);
    KeInitializeSpinLock(&devCtx->CaptureDspLock);
    KeInitializeSpinLock(&devCtx->HeadphoneVolLock);
    KeInitializeMutex(&devCtx->DiagMutex, 0U);
    KeInitializeMutex(&devCtx->CodecStateMutex, 0U);
    KeInitializeMutex(&devCtx->I2cMutex, 0U);
    ExInitializeFastMutex(&devCtx->El2AopPowerLock);
    {
        LARGE_INTEGER qpcFreq;
        qpcFreq.QuadPart = 0;
        (void)KeQueryPerformanceCounter(&qpcFreq);
        devCtx->QpcFreq = (qpcFreq.QuadPart > 0) ? (ULONGLONG)qpcFreq.QuadPart : 0ULL;
    }
    devCtx->AmpPollConsecErrors = 0U;
    devCtx->DiagActive          = 0;
    devCtx->WatchdogEnabled     = 0;
    devCtx->SafetyIdleTickCount = 0U;
    devCtx->TotalStreamsCreated         = 0;
    devCtx->TotalRtPacketsAllocated     = 0;
    devCtx->TotalRenderPacketsSubmitted = 0;
    devCtx->TotalAdmacTx0Irqs               = 0;
    devCtx->TotalDpcPacketsNotified         = 0;
    devCtx->TotalAopRxIrqs                  = 0;
    devCtx->TotalCaptureDpcNotified         = 0;
    devCtx->TotalCapturePacketsRead         = 0;
    devCtx->TotalCapturePacketsMaterialized = 0;
    devCtx->LastCapturePeakPcm16            = 0;
    devCtx->LastPacketSize              = 0U;
    devCtx->LastPacketCount             = 0U;
    devCtx->LastPeriodBytes             = 0U;
    devCtx->LastDmaBufBytes             = 0U;
    devCtx->LastExactMatch              = 0U;
    devCtx->Cs42DiagDirty               = 0;
    /* Initialize per-endpoint Volume & Mute topology state BEFORE ACX circuits are
     * created so AudioSrv / EndpointBuilder NEVER observes uninitialized 0/-96 dB or
     * muted defaults during initial endpoint enumeration! */
    AppleAudio_InitDefaultVolMuteStates(devCtx);

    /* Publish initial Device Parameters telemetry snapshot for live M2 visibility */
    AppleAudio_RecordStage(device, 10U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioFailStage", 0U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioFailStatus", 0U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioLastVolDb", (ULONG)devCtx->VolumeDbScaled);
    AppleAudio_WriteDiagRegUlong(device, L"AudioLastMute", devCtx->MutedByUser ? 1U : 0U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioStreamCount", 0U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioRtPkts", 0U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioAmpOk", 0U);
    AppleAudio_WriteDiagRegUlong(device, L"AudioHwReady", 0U);
    AppleAudio_PublishDiagTelemetry(devCtx);

    ACX_DEVICE_CONFIG acxDevCfg;
    ACX_DEVICE_CONFIG_INIT(&acxDevCfg);
    status = AcxDeviceInitialize(device, &acxDevCfg);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 11U, status);
        return status;
    }
    AppleAudio_RecordStage(device, 11U);

    /* Interrupts (admac-sio IRQ 760 + optional admac-aop-audio IRQ 359) are created in
     * EvtDevicePrepareHardware with explicit InterruptRaw/InterruptTranslated descriptors
     * so single-IRQ and dual-IRQ ACPI DSDTs both connect cleanly without PnP errors.
     */

    /* Create passive-level emergency mute work item for elevated-IRQL DSP trips */
    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleAudio_EvtEmergencyMuteWorkItem);
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &wiAttrs, &devCtx->EmergencyMuteWorkItem);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 12U, status);
        return status;
    }

    /* Create jack-detect & speaker safety watchdog timer (MUST be PASSIVE_LEVEL
     * because EvtSafetyTimer performs synchronous SPB I2C transfers; KMDF requires
     * one-shot Period == 0 for WdfExecutionLevelPassive timers, re-armed in callback!).
     */
    WDF_TIMER_CONFIG timerCfg;
    WDF_TIMER_CONFIG_INIT(&timerCfg, AppleAudio_EvtSafetyTimer);
    WDF_OBJECT_ATTRIBUTES timerAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject   = device;
    timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerCfg, &timerAttrs, &devCtx->SafetyWatchdogTimer);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 12U, status);
        return status;
    }
    AppleAudio_RecordStage(device, 12U);

    status = AppleAudio_CreateRenderCircuit(device, &devCtx->RenderCircuit);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 13U, status);
        return status;
    }
    AppleAudio_RecordStage(device, 13U);

    status = AppleAudio_CreateHeadphoneCircuit(device, &devCtx->HeadphoneCircuit);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 14U, status);
        return status;
    }
    AppleAudio_RecordStage(device, 14U);

    status = AppleAudio_CreateCaptureCircuit(device, &devCtx->CaptureCircuit);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 15U, status);
        return status;
    }
    AppleAudio_RecordStage(device, 15U);

    status = AppleAudio_CreateHdmiCircuit(device, &devCtx->HdmiCircuit);
    if (!NT_SUCCESS(status)) {
        AppleAudio_RecordFailure(device, 16U, status);
        return status;
    }
    AppleAudio_RecordStage(device, 16U);

    /* Register primary FDO with WinPE diagnostic control device (\Device\AppleAudioDiag) */
    BOOLEAN needCtrlCreate = FALSE;
    KIRQL oldIrql;
    KeAcquireSpinLock(&g_DiagLock, &oldIrql);
    if (g_DiagDevCtx == NULL) {
        g_DiagDevCtx = devCtx;
        ExReInitializeRundownProtection(&g_DiagRundown);
        g_DiagRundownActive = TRUE;
        needCtrlCreate = (g_DiagControlDevice == NULL) ? TRUE : FALSE;
    }
    KeReleaseSpinLock(&g_DiagLock, oldIrql);

    if (needCtrlCreate) {
        /* Non-fatal: ACX audio device continues normally even if control symlink already exists */
        (void)AppleAudio_CreateDiagControlDevice(Driver);
    }

    AppleAudio_RecordStage(device, 19U);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath) {
    KeInitializeSpinLock(&g_DiagLock);
    ExInitializeRundownProtection(&g_DiagRundown);
    g_DiagDevCtx        = NULL;
    g_DiagControlDevice = NULL;
    g_DiagRundownActive = FALSE;

    WDF_DRIVER_CONFIG wdfCfg;
    WDF_DRIVER_CONFIG_INIT(&wdfCfg, AppleAudio_EvtDeviceAdd);
    wdfCfg.EvtDriverUnload = AppleAudio_EvtDriverUnload;

    WDFDRIVER driver = NULL;
    NTSTATUS status = WdfDriverCreate(DriverObject, RegistryPath,
                                      WDF_NO_OBJECT_ATTRIBUTES, &wdfCfg, &driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ACX_DRIVER_CONFIG acxCfg;
    ACX_DRIVER_CONFIG_INIT(&acxCfg);
    return AcxDriverInitialize(driver, &acxCfg);
}

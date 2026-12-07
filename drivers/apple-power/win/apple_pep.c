/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ApplePower — Windows 11 ARM64 PoFx PEP Plugin & Multi-SoC Cluster DVFS Shell
 *
 * Matches: ACPI\APPL0006
 * Bridges Windows PoFx Processor Power Management (PPM) notifications
 * (PEP_NOTIFY_PPM_QUERY_CAPABILITIES, QUERY_IDLE_STATES_V2, IDLE_EXECUTE,
 *  IDLE_COMPLETE, QUERY_PERF_CAPABILITIES, PERF_SET) and an autonomous turbo
 * governor directly into core/apple_dvfs_pep.c for T6041 (4E+6P+6P),
 * T6040, T8132, T8112 (4E+4P), T602x, and T8103.
 */

#include "apple_power_win.h"
#include <intrin.h>

#define APPLE_PEP_GOVERNOR_PERIOD_MS    APPLE_DVFS_GOVERNOR_TICK_MS /* 50 ms utilization governor */
#define APPLE_SYS_INFO_PROC_PERF_CLASS  8u /* SystemProcessorPerformanceInformation */

typedef struct _APPLE_SYS_PROC_PERF_INFO {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime; /* Includes IdleTime */
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG         InterruptCount;
    ULONG         ReservedPad;
} APPLE_SYS_PROC_PERF_INFO, *PAPPLE_SYS_PROC_PERF_INFO;

C_ASSERT(sizeof(APPLE_SYS_PROC_PERF_INFO) == 48u);

typedef NTSTATUS (NTAPI *PFN_APPLE_ZW_QUERY_SYSTEM_INFO)(
    _In_      ULONG  SystemInformationClass,
    _Out_     PVOID  SystemInformation,
    _In_      ULONG  SystemInformationLength,
    _Out_opt_ PULONG ReturnLength
);

typedef struct _APPLE_PEP_CONTEXT {
    WDFDEVICE                      Device;
    KSPIN_LOCK                     DvfsLock;
    WDFTIMER                       TurboTimer;
    ULONG                          MmioCount;
    APPLE_MMIO_REGION              Mmio[APPLE_POWER_MAX_MMIO_REGIONS];
    apple_soc_id_t                 SocId;
    apple_dvfs_pep_t               Dvfs;
    apple_pep_proc_table_t         ProcTable;
    apple_dvfs_util_tracker_t      UtilTracker;
    PFN_APPLE_ZW_QUERY_SYSTEM_INFO ZwQuerySystemInfo;
    APPLE_SYS_PROC_PERF_INFO       PerfBuf[APPLE_DVFS_MAX_CPUS];
    LARGE_INTEGER                  QpcFreq;
    LARGE_INTEGER                  LastGovQpc;
    BOOLEAN                        PluginRegistered;
    BOOLEAN                        OsPerfDriven;
    volatile LONG                  InD0;
} APPLE_PEP_CONTEXT, *PAPPLE_PEP_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_PEP_CONTEXT, ApplePepGetContext)

static PEP_KERNEL_INFORMATION  g_PepKernelInfo;
static PAPPLE_PEP_CONTEXT      g_ActivePepCtx = NULL;

/* ==========================================================================
 * MMIO Callbacks for Freestanding core/apple_dvfs_pep.c (Bounds-Checked)
 * ========================================================================== */

static uint64_t
ApplePepMmioRegionSize(
    _In_ void    *Ctx,
    _In_ uint32_t ClusterIdx
)
{
    PAPPLE_PEP_CONTEXT pep = (PAPPLE_PEP_CONTEXT)Ctx;
    if (pep == NULL || ClusterIdx >= pep->MmioCount || pep->Mmio[ClusterIdx].VirtBase == NULL) {
        return 0ULL;
    }
    return (uint64_t)pep->Mmio[ClusterIdx].Length;
}

static uint64_t
ApplePepMmioRead64(
    _In_ void    *Ctx,
    _In_ uint32_t ClusterIdx,
    _In_ uint64_t Offset
)
{
    PAPPLE_PEP_CONTEXT pep = (PAPPLE_PEP_CONTEXT)Ctx;
    if (pep == NULL || ClusterIdx >= pep->MmioCount || pep->Mmio[ClusterIdx].VirtBase == NULL) {
        return 0ULL;
    }
    uint64_t len = (uint64_t)pep->Mmio[ClusterIdx].Length;
    if (Offset > len || (len - Offset) < sizeof(uint64_t)) {
        return 0ULL;
    }
    volatile uint64_t *reg = (volatile uint64_t *)((uint8_t *)pep->Mmio[ClusterIdx].VirtBase + Offset);
    return READ_REGISTER_ULONG64((PULONG64)reg);
}

static void
ApplePepMmioWrite64(
    _In_ void    *Ctx,
    _In_ uint32_t ClusterIdx,
    _In_ uint64_t Offset,
    _In_ uint64_t Val
)
{
    PAPPLE_PEP_CONTEXT pep = (PAPPLE_PEP_CONTEXT)Ctx;
    if (pep == NULL || ClusterIdx >= pep->MmioCount || pep->Mmio[ClusterIdx].VirtBase == NULL) {
        return;
    }
    uint64_t len = (uint64_t)pep->Mmio[ClusterIdx].Length;
    if (Offset > len || (len - Offset) < sizeof(uint64_t)) {
        return;
    }
    volatile uint64_t *reg = (volatile uint64_t *)((uint8_t *)pep->Mmio[ClusterIdx].VirtBase + Offset);
    WRITE_REGISTER_ULONG64((PULONG64)reg, Val);
}

static void
ApplePepUdelay(
    _In_ void    *Ctx,
    _In_ uint32_t Usec
)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(Usec);
}

/* ==========================================================================
 * SoC Auto-Detection & Processor Index -> (Cluster, Core) Mapping Helper
 * ========================================================================== */

static apple_soc_id_t
ApplePepDetectSoc(
    _In_ ULONG MmioCount
)
{
    uint32_t midrPart = 0u;
#if defined(_M_ARM64) && defined(ARM64_SYSREG)
    uint64_t midr = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 0));
    midrPart = (uint32_t)((midr >> 4) & 0xFFFu);
#endif
    ULONG activeCpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    return apple_dvfs_detect_soc(midrPart, (uint32_t)MmioCount, (uint32_t)activeCpus);
}

static BOOLEAN
ApplePepResolveHandleLocked(
    _Inout_ PAPPLE_PEP_CONTEXT Ctx,
    _In_    PEPHANDLE          ProcessorHandle,
    _Out_   uint32_t          *OutCluster,
    _Out_   uint32_t          *OutCore
)
{
    uint64_t handleKey = (uint64_t)(ULONG_PTR)ProcessorHandle;
    if (handleKey == 0ULL) {
        return FALSE;
    }
    return apple_pep_proc_table_bind_hint(&Ctx->ProcTable,
                                          &Ctx->Dvfs,
                                          handleKey,
                                          APPLE_PEP_CPU_HINT_AUTO,
                                          NULL,
                                          OutCluster,
                                          OutCore)
               ? TRUE
               : FALSE;
}

/* ==========================================================================
 * PoFx PEP Processor Notification Callback
 * ========================================================================== */

static BOOLEAN
ApplePepAcceptProcessorNotification(
    _In_    PEPHANDLE ProcessorHandle,
    _In_    ULONG     Notification,
    _Inout_ PVOID     Data
)
{
    PAPPLE_PEP_CONTEXT ctx = (PAPPLE_PEP_CONTEXT)InterlockedCompareExchangePointer(
        (volatile PVOID *)&g_ActivePepCtx, NULL, NULL);
    if (ctx == NULL || !ctx->Dvfs.initialized || Data == NULL) {
        return FALSE;
    }

    switch (Notification) {
        case PEP_NOTIFY_PPM_QUERY_CAPABILITIES: {
            PPEP_PPM_QUERY_CAPABILITIES caps = (PPEP_PPM_QUERY_CAPABILITIES)Data;
            if (ProcessorHandle != NULL) {
                KIRQL oldIrql;
                uint32_t clIdx = 0u;
                uint32_t coreIdx = 0u;
                KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
                (void)ApplePepResolveHandleLocked(ctx, ProcessorHandle, &clIdx, &coreIdx);
                KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
            }
            caps->FeedbackCounterCount = 0; /* No feedback counters advertised */
            caps->IdleStateCount = 1;       /* Lock-free C1 WFI (safe at HIGH_LEVEL) */
            caps->PerformanceStatesSupported = TRUE;
            caps->ParkingSupported = FALSE;
            return TRUE;
        }

        case PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2: {
            PPEP_PPM_QUERY_IDLE_STATES_V2 idle = (PPEP_PPM_QUERY_IDLE_STATES_V2)Data;
            apple_cstate_desc_t tbl[1];
            uint32_t n = apple_dvfs_get_cstate_table(tbl, 1u);
            for (uint32_t i = 0u; i < n && i < idle->Count; i++) {
                idle->IdleStates[i].Ulong = 0u;
                idle->IdleStates[i].Interruptible = 1u;
                idle->IdleStates[i].CacheCoherent = 1u;
                idle->IdleStates[i].Latency = tbl[i].latency_100ns;
                idle->IdleStates[i].BreakEvenDuration = tbl[i].residency_100ns;
                idle->IdleStates[i].PlatformOnly = 0u;
            }
            return TRUE;
        }

        case PEP_NOTIFY_PPM_IDLE_EXECUTE: {
            /* Runs at HIGH_LEVEL with interrupts disabled: MUST remain lock-free! */
            PPEP_PPM_IDLE_EXECUTE exec = (PPEP_PPM_IDLE_EXECUTE)Data;
#if defined(_M_ARM64)
            __wfi();
#endif
            exec->Status = STATUS_SUCCESS;
            return TRUE;
        }

        case PEP_NOTIFY_PPM_IDLE_COMPLETE: {
            return TRUE;
        }

        case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {
            PPEP_PPM_QUERY_PERF_CAPABILITIES perfCaps = (PPEP_PPM_QUERY_PERF_CAPABILITIES)Data;
            uint32_t clusterIdx = 0u;
            uint32_t coreIdx = 0u;
            uint32_t domainMembers = 0u;
            BOOLEAN resolved = FALSE;

            KIRQL oldIrql;
            KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
            if (ctx->Dvfs.initialized &&
                ApplePepResolveHandleLocked(ctx, ProcessorHandle, &clusterIdx, &coreIdx)) {
                domainMembers = ctx->Dvfs.clusters[clusterIdx].desc.core_count;
                resolved = TRUE;
            }
            KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);

            if (!resolved) {
                return FALSE;
            }
            perfCaps->HighestPerformance         = 100;
            perfCaps->NominalPerformance         = 95;
            perfCaps->LowestNonlinearPerformance = 25;
            perfCaps->LowestPerformance          = 1;
            perfCaps->DomainId                   = clusterIdx;
            perfCaps->DomainMembers              = domainMembers;
            return TRUE;
        }

        case PEP_NOTIFY_PPM_PERF_SET: {
            PPEP_PPM_PERF_SET perfSet = (PPEP_PPM_PERF_SET)Data;
            uint32_t clusterIdx = 0u;
            uint32_t coreIdx = 0u;
            BOOLEAN resolved = FALSE;
            uint32_t pct = (perfSet->DesiredPerformance > 100u) ? 100u : perfSet->DesiredPerformance;
            if (pct >= 80u) {
                pct = 100u;
            }

            KIRQL oldIrql;
            KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
            if (ctx->Dvfs.initialized &&
                ApplePepResolveHandleLocked(ctx, ProcessorHandle, &clusterIdx, &coreIdx)) {
                ctx->OsPerfDriven = TRUE;
                (void)apple_dvfs_set_cluster_perf_pct(&ctx->Dvfs, clusterIdx, pct);
                resolved = TRUE;
            }
            KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
            return resolved;
        }

        default:
            return FALSE;
    }
}

/* ==========================================================================
 * Fast 50 ms Utilization-Driven E-Cluster / P-Cluster DVFS Governor Timer
 * ========================================================================== */

static uint32_t
ApplePepComputeElapsedMs(
    _Inout_ PAPPLE_PEP_CONTEXT Ctx
)
{
    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
    uint32_t dtMs = APPLE_PEP_GOVERNOR_PERIOD_MS;

    if (Ctx->QpcFreq.QuadPart > 0LL && Ctx->LastGovQpc.QuadPart > 0LL &&
        now.QuadPart > Ctx->LastGovQpc.QuadPart) {
        ULONGLONG deltaTicks = (ULONGLONG)(now.QuadPart - Ctx->LastGovQpc.QuadPart);
        ULONGLONG freq = (ULONGLONG)Ctx->QpcFreq.QuadPart;
        ULONGLONG ms = (deltaTicks * 1000ULL) / freq;
        if (ms < 10ULL) {
            ms = 10ULL;
        } else if (ms > 500ULL) {
            ms = 500ULL;
        }
        dtMs = (uint32_t)ms;
    }
    Ctx->LastGovQpc = now;
    return dtMs;
}

static VOID
ApplePepTurboTimerFunc(
    _In_ WDFTIMER Timer
)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_PEP_CONTEXT ctx = ApplePepGetContext(device);
    if (!ctx->Dvfs.initialized || InterlockedCompareExchange(&ctx->InD0, 0, 0) == 0) {
        return;
    }

    /* When Windows PoFx is not actively driving PERF_SET (e.g. Demand-Start PnP
     * bind after inbox PEP), sample per-CPU idle/busy time deltas at PASSIVE_LEVEL
     * and smoothly scale E-cluster (600..2424 MHz) & P-cluster (660..3492 MHz)
     * subject to active SMC thermal ceilings. */
    if (!ctx->OsPerfDriven && ctx->ZwQuerySystemInfo != NULL) {
        ULONG activeCpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
        if (activeCpus > APPLE_DVFS_MAX_CPUS) {
            activeCpus = APPLE_DVFS_MAX_CPUS;
        }
        if (activeCpus > 0u) {
            ULONG bufBytes = activeCpus * (ULONG)sizeof(APPLE_SYS_PROC_PERF_INFO);
            ULONG retLen = 0u;
            NTSTATUS qSt = ctx->ZwQuerySystemInfo(APPLE_SYS_INFO_PROC_PERF_CLASS,
                                                  ctx->PerfBuf,
                                                  bufBytes,
                                                  &retLen);
            if (NT_SUCCESS(qSt) && retLen >= sizeof(APPLE_SYS_PROC_PERF_INFO)) {
                uint32_t sampleCount = (uint32_t)(retLen / sizeof(APPLE_SYS_PROC_PERF_INFO));
                if (sampleCount > (uint32_t)activeCpus) {
                    sampleCount = (uint32_t)activeCpus;
                }
                apple_cpu_time_sample_t samples[APPLE_DVFS_MAX_CPUS];
                for (uint32_t i = 0u; i < sampleCount; i++) {
                    samples[i].idle_100ns   = (uint64_t)ctx->PerfBuf[i].IdleTime.QuadPart;
                    samples[i].kernel_100ns = (uint64_t)ctx->PerfBuf[i].KernelTime.QuadPart;
                    samples[i].user_100ns   = (uint64_t)ctx->PerfBuf[i].UserTime.QuadPart;
                }
                uint32_t dtMs = ApplePepComputeElapsedMs(ctx);

                KIRQL oldIrql;
                KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
                if (ctx->Dvfs.initialized && !ctx->OsPerfDriven) {
                    (void)apple_dvfs_util_sample_and_govern(&ctx->Dvfs,
                                                            &ctx->UtilTracker,
                                                            samples,
                                                            sampleCount,
                                                            dtMs,
                                                            NULL);
                }
                KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
            }
        }
    }

    if (InterlockedCompareExchange(&ctx->InD0, 0, 0) != 0 && ctx->TurboTimer != NULL) {
        WdfTimerStart(ctx->TurboTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_PEP_GOVERNOR_PERIOD_MS));
    }
}

/* ==========================================================================
 * Cross-Module Thermal Ceiling & Temperature Hooks (Called by apple_smc_batt.c)
 * ========================================================================== */

VOID
ApplePepApplyGlobalThermalCeiling(
    _In_ uint32_t CeilingPct
)
{
    PAPPLE_PEP_CONTEXT ctx = (PAPPLE_PEP_CONTEXT)InterlockedCompareExchangePointer(
        (volatile PVOID *)&g_ActivePepCtx, NULL, NULL);
    if (ctx == NULL || !ctx->Dvfs.initialized) {
        return;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
    (void)apple_dvfs_set_global_thermal_ceiling(&ctx->Dvfs, CeilingPct);
    KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
}

VOID
ApplePepApplyThermalTemp(
    _In_ int32_t  PeakDeciC,
    _In_ BOOLEAN  SensorFailed,
    _In_ uint32_t FanCtrlCeilingPct
)
{
    PAPPLE_PEP_CONTEXT ctx = (PAPPLE_PEP_CONTEXT)InterlockedCompareExchangePointer(
        (volatile PVOID *)&g_ActivePepCtx, NULL, NULL);
    if (ctx == NULL || !ctx->Dvfs.initialized) {
        return;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
    /* First apply PEP two-tier 95C/105C hysteresis guardrail */
    (void)apple_dvfs_apply_thermal_temp(&ctx->Dvfs, PeakDeciC, SensorFailed ? true : false);
    /* Enforce the stricter of PEP guardrail and fan-controller curve (e.g. fanless 85..106C) */
    if (FanCtrlCeilingPct < ctx->Dvfs.global_thermal_ceiling_pct) {
        (void)apple_dvfs_set_global_thermal_ceiling(&ctx->Dvfs, FanCtrlCeilingPct);
    }
    KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
}

/* ==========================================================================
 * KMDF PrepareHardware / ReleaseHardware / D0Entry / D0Exit for ACPI\APPL0006
 * ========================================================================== */

static NTSTATUS
ApplePepEvtPrepareHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);

    PAPPLE_PEP_CONTEXT ctx = ApplePepGetContext(Device);
    for (ULONG i = 0; i < ctx->MmioCount; i++) {
        if (ctx->Mmio[i].VirtBase != NULL) {
            MmUnmapIoSpace(ctx->Mmio[i].VirtBase, ctx->Mmio[i].Length);
            ctx->Mmio[i].VirtBase = NULL;
            ctx->Mmio[i].Length   = 0u;
        }
    }
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ctx->MmioCount = 0;

    for (ULONG i = 0; i < count && ctx->MmioCount < APPLE_POWER_MAX_MMIO_REGIONS; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc->Type == CmResourceTypeMemory && desc->u.Memory.Length > 0u) {
            PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                      desc->u.Memory.Length,
                                      PAGE_READWRITE | PAGE_NOCACHE);
            if (va == NULL) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            ctx->Mmio[ctx->MmioCount].PhysBase = desc->u.Memory.Start;
            ctx->Mmio[ctx->MmioCount].Length   = desc->u.Memory.Length;
            ctx->Mmio[ctx->MmioCount].VirtBase = va;
            ctx->MmioCount++;
        }
    }

    ctx->SocId = ApplePepDetectSoc(ctx->MmioCount);

    apple_dvfs_mmio_ops_t ops;
    RtlZeroMemory(&ops, sizeof(ops));
    ops.read64      = ApplePepMmioRead64;
    ops.write64     = ApplePepMmioWrite64;
    ops.udelay      = ApplePepUdelay;
    ops.ctx         = ctx;
    ops.region_size = ApplePepMmioRegionSize;

    /* Initializes all clusters (warm-attaching if m1n1 already enabled APSC,
     * using expanded 0x80000 0x440F8/0x78000 span when mapped, staying safe on
     * 0x40000 apertures, and safely degrading if MmioCount == 0). */
    apple_dvfs_status_t dvfsSt = apple_dvfs_init(&ctx->Dvfs, ctx->SocId, &ops);
    if (dvfsSt != APPLE_DVFS_OK) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    apple_pep_proc_table_init(&ctx->ProcTable, &ctx->Dvfs);
    apple_dvfs_util_tracker_init(&ctx->UtilTracker);

    if (ctx->ZwQuerySystemInfo == NULL) {
        UNICODE_STRING routineName;
        RtlInitUnicodeString(&routineName, L"ZwQuerySystemInformation");
        ctx->ZwQuerySystemInfo =
            (PFN_APPLE_ZW_QUERY_SYSTEM_INFO)MmGetSystemRoutineAddress(&routineName);
    }

    (void)InterlockedExchangePointer((volatile PVOID *)&g_ActivePepCtx, ctx);

    /* Best-effort PoFx PEP registration: if Windows already bound an inbox PEP
     * before Demand-Start PnP enumeration, do NOT fail device start — our
     * autonomous turbo governor + SMC thermal guardrails continue running cleanly. */
    if (!ctx->PluginRegistered) {
        PEP_INFORMATION pepInfo;
        RtlZeroMemory(&pepInfo, sizeof(pepInfo));
        pepInfo.Version = PEP_INFORMATION_VERSION;
        pepInfo.Size    = sizeof(pepInfo);
        pepInfo.AcceptProcessorNotification = ApplePepAcceptProcessorNotification;

        RtlZeroMemory(&g_PepKernelInfo, sizeof(g_PepKernelInfo));
        g_PepKernelInfo.Version = PEP_KERNEL_INFORMATION_V3;
        g_PepKernelInfo.Size    = sizeof(g_PepKernelInfo);

        NTSTATUS status = PoFxRegisterPlugin(&pepInfo, &g_PepKernelInfo);
        if (NT_SUCCESS(status)) {
            ctx->PluginRegistered = TRUE;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
ApplePepEvtD0Entry(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
)
{
    UNREFERENCED_PARAMETER(PreviousState);

    PAPPLE_PEP_CONTEXT ctx = ApplePepGetContext(Device);
    (void)InterlockedExchange(&ctx->InD0, 1);

    if (ctx->Dvfs.initialized) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
        apple_dvfs_util_tracker_init(&ctx->UtilTracker);
        KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
    }
    ctx->LastGovQpc = KeQueryPerformanceCounter(&ctx->QpcFreq);

    if (ctx->TurboTimer != NULL) {
        WdfTimerStart(ctx->TurboTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_PEP_GOVERNOR_PERIOD_MS));
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
ApplePepEvtD0Exit(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
)
{
    UNREFERENCED_PARAMETER(TargetState);

    PAPPLE_PEP_CONTEXT ctx = ApplePepGetContext(Device);
    (void)InterlockedExchange(&ctx->InD0, 0);

    if (ctx->TurboTimer != NULL) {
        /* Double-stop after clearing InD0 eliminates one-shot re-arm race cleanly. */
        WdfTimerStop(ctx->TurboTimer, TRUE);
        WdfTimerStop(ctx->TurboTimer, TRUE);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
ApplePepEvtReleaseHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    PAPPLE_PEP_CONTEXT ctx = ApplePepGetContext(Device);
    (void)InterlockedExchange(&ctx->InD0, 0);

    if (ctx->TurboTimer != NULL) {
        /* Double-stop after clearing InD0 eliminates one-shot re-arm race cleanly. */
        WdfTimerStop(ctx->TurboTimer, TRUE);
        WdfTimerStop(ctx->TurboTimer, TRUE);
    }

    (void)InterlockedCompareExchangePointer((volatile PVOID *)&g_ActivePepCtx, NULL, ctx);

    KIRQL oldIrql;
    KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
    ctx->Dvfs.initialized = false;
    KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);

    for (ULONG i = 0; i < ctx->MmioCount; i++) {
        if (ctx->Mmio[i].VirtBase != NULL) {
            MmUnmapIoSpace(ctx->Mmio[i].VirtBase, ctx->Mmio[i].Length);
            ctx->Mmio[i].VirtBase = NULL;
            ctx->Mmio[i].Length   = 0u;
        }
    }
    ctx->MmioCount = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePepDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ApplePepEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ApplePepEvtReleaseHardware;
    pnp.EvtDeviceD0Entry         = ApplePepEvtD0Entry;
    pnp.EvtDeviceD0Exit          = ApplePepEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_PEP_CONTEXT);
    attrs.EvtCleanupCallback = AsiWinVlinkOnPnpDeviceCleanup;

    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    AsiWinVlinkOnPnpDeviceCreated(Driver);

    PAPPLE_PEP_CONTEXT ctx = ApplePepGetContext(device);
    ctx->Device = device;
    KeInitializeSpinLock(&ctx->DvfsLock);

    /* KMDF forbids Period != 0 with WdfExecutionLevelPassive (returns STATUS_NOT_SUPPORTED
     * 0xC00000BB); use a one-shot passive timer and re-arm inside ApplePepTurboTimerFunc. */
    WDF_TIMER_CONFIG tCfg;
    WDF_TIMER_CONFIG_INIT(&tCfg, ApplePepTurboTimerFunc);
    WDF_OBJECT_ATTRIBUTES tAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&tAttrs);
    tAttrs.ParentObject = device;
    tAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tCfg, &tAttrs, &ctx->TurboTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Unified ApplePower.sys DriverEntry & Multi-HID EvtDeviceAdd Dispatcher
 * ========================================================================== */

static APPLE_POWER_DEV_ROLE
ApplePowerClassifyDevice(
    _In_ PWDFDEVICE_INIT DeviceInit
)
{
    WDFMEMORY mem = NULL;
    NTSTATUS status = WdfFdoInitAllocAndQueryProperty(DeviceInit,
                                                      DevicePropertyHardwareID,
                                                      PagedPool,
                                                      WDF_NO_OBJECT_ATTRIBUTES,
                                                      &mem);
    if (!NT_SUCCESS(status) || mem == NULL) {
        return ApplePowerRoleUnknown;
    }

    size_t bufBytes = 0u;
    PCWSTR multiSz = (PCWSTR)WdfMemoryGetBuffer(mem, &bufBytes);
    APPLE_POWER_DEV_ROLE role = ApplePowerRoleUnknown;

    if (multiSz != NULL && bufBytes >= sizeof(WCHAR)) {
        size_t maxChars = bufBytes / sizeof(WCHAR);
        size_t pos = 0u;
        while (pos < maxChars && multiSz[pos] != L'\0') {
            PCWSTR cur = &multiSz[pos];
            size_t len = 0u;
            while (len < (maxChars - pos) && cur[len] != L'\0') {
                len++;
            }
            if (len < (maxChars - pos)) {
                if (wcsstr(cur, L"APPL0006") != NULL) {
                    role = ApplePowerRolePep;
                    break;
                }
                if (wcsstr(cur, L"APPL0007") != NULL) {
                    role = ApplePowerRoleSmcBatt;
                    break;
                }
                if (wcsstr(cur, L"APPL0008") != NULL) {
                    role = ApplePowerRoleUcmPd;
                    break;
                }
                if (wcsstr(cur, L"APPL000C") != NULL) {
                    role = ApplePowerRoleAtcPhy;
                    break;
                }
            }
            pos += len + 1u;
        }
    }

    WdfObjectDelete(mem);
    return role;
}

static NTSTATUS
ApplePowerEvtDriverDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    switch (ApplePowerClassifyDevice(DeviceInit)) {
        case ApplePowerRolePep:
            return ApplePepDeviceAdd(Driver, DeviceInit);
        case ApplePowerRoleSmcBatt:
            return AppleSmcBattDeviceAdd(Driver, DeviceInit);
        case ApplePowerRoleUcmPd:
            return AppleUcmPdDeviceAdd(Driver, DeviceInit);
        case ApplePowerRoleAtcPhy:
            return AppleAtcPhyDeviceAdd(Driver, DeviceInit);
        default:
            return STATUS_NO_SUCH_DEVICE;
    }
}

static VOID
ApplePowerEvtDriverUnload(
    _In_ WDFDRIVER Driver
)
{
    UNREFERENCED_PARAMETER(Driver);
    AsiWinVlinkDestroyControlDevice();
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, ApplePowerEvtDriverDeviceAdd);
    cfg.EvtDriverUnload = ApplePowerEvtDriverUnload;

    WDFDRIVER driver = WDF_NO_HANDLE;
    NTSTATUS status = WdfDriverCreate(DriverObject,
                                      RegistryPath,
                                      WDF_NO_OBJECT_ATTRIBUTES,
                                      &cfg,
                                      &driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Initialize \\.\AsiWinLink EL2 VLink control device lock (non-fatal if omitted). */
    (void)AsiWinVlinkDriverInit(driver);
    return STATUS_SUCCESS;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ApplePower — Windows 11 ARM64 Multi-SoC Cluster DVFS & Thermal/Standby Guard Shell
 *
 * Matches: ACPI\APPL0006
 * Coexists cleanly with Windows 11 inbox ACPI _CPC Rev 3 (EL2 hv_win_cppc @ 0xF4009000)
 * and _LPI idle states without registering a conflicting PoFx PEP plugin:
 *   - When EL2 CPPC v3 magic ("CPPC" @ 0xF4009038) is present: Windows PPM + EL2
 *     hv_win_cppc own CLUSTER_PSTATE exclusively (0.60..3.49 GHz on T8112); ApplePower
 *     only enforces downward thermal clamping (>= 85 C) and Modern Standby P1 floor.
 *   - Legacy fallback (EL2 CPPC v3 absent): drives the autonomous 50 ms utilization
 *     governor via core/apple_dvfs_pep.c for T6041 (4E+6P+6P), T6040, T8132, T8112
 *     (4E+4P), T602x, and T8103.
 */

#include "apple_power_win.h"
#include <intrin.h>

#define APPLE_PEP_GOVERNOR_PERIOD_MS    APPLE_DVFS_GOVERNOR_TICK_MS /* 50 ms governor / thermal clamp */
#define APPLE_SYS_INFO_PROC_PERF_CLASS  8u /* SystemProcessorPerformanceInformation */

/* EL2 ACPI _CPC Rev 3 MMIO page (hv_win_cppc @ 0xF4009000, magic "CPPC" @ +0x38) */
#define APPLE_EL2_CPPC_MMIO_PA          0xF4009000ULL
#define APPLE_EL2_CPPC_MMIO_SIZE        0x1000u
#define APPLE_EL2_CPPC_OFF_MAGIC        0x38u
#define APPLE_EL2_CPPC_MAGIC            0x43505043u /* "CPPC" */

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
    apple_dvfs_util_tracker_t      UtilTracker;
    PFN_APPLE_ZW_QUERY_SYSTEM_INFO ZwQuerySystemInfo;
    APPLE_SYS_PROC_PERF_INFO       PerfBuf[APPLE_DVFS_MAX_CPUS];
    LARGE_INTEGER                  QpcFreq;
    LARGE_INTEGER                  LastGovQpc;
    BOOLEAN                        El2CppcActive;
    uint32_t                       ThermalCeilingPct;
    volatile LONG                  InD0;
    /* Modern Standby (S0ix / DRIPS) Floor State */
    volatile LONG                  StandbyFloorActive;
    uint32_t                       SavedPerfPct[APPLE_DVFS_MAX_CLUSTERS];
} APPLE_PEP_CONTEXT, *PAPPLE_PEP_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_PEP_CONTEXT, ApplePepGetContext)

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
 * SoC Auto-Detection & EL2 ACPI CPPC v3 Presence Probe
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

/* Briefly map the 4 KiB EL2 CPPC v3 page @ 0xF4009000, check magic "CPPC" @ +0x38
 * (0xF4009038), and immediately unmap. Returns TRUE iff EL2 hv_win_cppc is active. */
static BOOLEAN
ApplePepProbeEl2Cppc(void)
{
    PHYSICAL_ADDRESS cppcPhys;
    cppcPhys.QuadPart = (LONGLONG)APPLE_EL2_CPPC_MMIO_PA;

    PVOID cppcVa = MmMapIoSpaceEx(cppcPhys,
                                  APPLE_EL2_CPPC_MMIO_SIZE,
                                  PAGE_READWRITE | PAGE_NOCACHE);
    if (cppcVa == NULL) {
        return FALSE;
    }

    ULONG magic = READ_REGISTER_ULONG((PULONG)((PUCHAR)cppcVa + APPLE_EL2_CPPC_OFF_MAGIC));
    MmUnmapIoSpace(cppcVa, APPLE_EL2_CPPC_MMIO_SIZE);
    return (magic == APPLE_EL2_CPPC_MAGIC) ? TRUE : FALSE;
}

/* ==========================================================================
 * Fast 50 ms DVFS Governor (Legacy Fallback) / Thermal Clamp Timer (CPPC v3)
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
    if (!ctx->Dvfs.initialized ||
        InterlockedCompareExchange(&ctx->InD0, 0, 0) == 0 ||
        InterlockedCompareExchange(&ctx->StandbyFloorActive, 0, 0) != 0) {
        return;
    }

    if (ctx->El2CppcActive) {
        /* EL2 ACPI _CPC Rev 3 (0xF4009000) is active: when ThermalCeilingPct >= 100%,
         * do NOT write CLUSTER_PSTATE so Windows PPM + EL2 hv_win_cppc own DVFS
         * exclusively (0.60..3.49 GHz on T8112). Only enforce downward CLUSTER_PSTATE
         * clamping when SMC thermal protection is active (ThermalCeilingPct < 100%). */
        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
        if (ctx->Dvfs.initialized &&
            InterlockedCompareExchange(&ctx->StandbyFloorActive, 0, 0) == 0 &&
            ctx->ThermalCeilingPct < 100u) {
            (void)apple_dvfs_clamp_thermal_ceiling(&ctx->Dvfs, ctx->ThermalCeilingPct);
        }
        KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
    } else if (ctx->ZwQuerySystemInfo != NULL) {
        /* Legacy fallback when EL2 CPPC v3 page is absent: sample per-CPU idle/busy
         * time deltas at PASSIVE_LEVEL and smoothly scale E-cluster (600..2424 MHz) &
         * P-cluster (660..3492 MHz) subject to active SMC thermal ceilings. */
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
                if (ctx->Dvfs.initialized && !ctx->El2CppcActive &&
                    InterlockedCompareExchange(&ctx->StandbyFloorActive, 0, 0) == 0) {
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

    if (InterlockedCompareExchange(&ctx->InD0, 0, 0) != 0 &&
        InterlockedCompareExchange(&ctx->StandbyFloorActive, 0, 0) == 0 &&
        ctx->TurboTimer != NULL) {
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

    if (CeilingPct > 100u) {
        CeilingPct = 100u;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
    if (ctx->Dvfs.initialized) {
        ctx->ThermalCeilingPct = CeilingPct;
        if (ctx->El2CppcActive) {
            (void)apple_dvfs_clamp_thermal_ceiling(&ctx->Dvfs, CeilingPct);
        } else {
            (void)apple_dvfs_set_global_thermal_ceiling(&ctx->Dvfs, CeilingPct);
        }
    }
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

    if (FanCtrlCeilingPct > 100u) {
        FanCtrlCeilingPct = 100u;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
    if (ctx->Dvfs.initialized) {
        if (ctx->El2CppcActive) {
            /* Evaluate PEP two-tier 95C/105C hysteresis guardrail + fan/fanless curve
             * without writing CLUSTER_PSTATE while unthrottled (ceiling >= 100%). */
            uint32_t effCeiling = apple_dvfs_eval_thermal_temp(
                &ctx->Dvfs, PeakDeciC, SensorFailed ? true : false);
            if (FanCtrlCeilingPct < effCeiling) {
                effCeiling = FanCtrlCeilingPct;
            }
            ctx->ThermalCeilingPct = effCeiling;
            (void)apple_dvfs_clamp_thermal_ceiling(&ctx->Dvfs, effCeiling);
        } else {
            /* First apply PEP two-tier 95C/105C hysteresis guardrail */
            (void)apple_dvfs_apply_thermal_temp(&ctx->Dvfs, PeakDeciC, SensorFailed ? true : false);
            /* Enforce the stricter of PEP guardrail and fan-controller curve (e.g. fanless 85..106C) */
            if (FanCtrlCeilingPct < ctx->Dvfs.global_thermal_ceiling_pct) {
                (void)apple_dvfs_set_global_thermal_ceiling(&ctx->Dvfs, FanCtrlCeilingPct);
            }
            ctx->ThermalCeilingPct = ctx->Dvfs.global_thermal_ceiling_pct;
        }
    }
    KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
}

VOID
ApplePepSetStandbyFloor(
    _In_ BOOLEAN ClampFloor
)
{
    PAPPLE_PEP_CONTEXT ctx = (PAPPLE_PEP_CONTEXT)InterlockedCompareExchangePointer(
        (volatile PVOID *)&g_ActivePepCtx, NULL, NULL);
    if (ctx == NULL || !ctx->Dvfs.initialized) {
        return;
    }

    if (ClampFloor) {
        (void)InterlockedExchange(&ctx->StandbyFloorActive, 1);
        /* Pause 50 ms governor timer so ApplePower generates ZERO periodic timer wakeups in DRIPS */
        if (ctx->TurboTimer != NULL) {
            WdfTimerStop(ctx->TurboTimer, FALSE);
        }

        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
        if (ctx->Dvfs.initialized) {
            for (uint32_t c = 0u; c < ctx->Dvfs.profile.cluster_count && c < APPLE_DVFS_MAX_CLUSTERS; c++) {
                ctx->SavedPerfPct[c] = ctx->Dvfs.clusters[c].requested_perf_pct;
                /* Clamp E & P clusters to P1 minimum MHz (600 / 660 MHz on T8112) */
                (void)apple_dvfs_set_cluster_perf_pct(&ctx->Dvfs, c, 0u);
            }
        }
        KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);
    } else {
        (void)InterlockedExchange(&ctx->StandbyFloorActive, 0);

        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->DvfsLock, &oldIrql);
        if (ctx->Dvfs.initialized) {
            if (ctx->El2CppcActive) {
                /* Let Windows PPM + EL2 CPPC v3 manage P-states naturally on wake;
                 * only enforce downward clamping if thermal throttling is active. */
                if (ctx->ThermalCeilingPct < 100u) {
                    (void)apple_dvfs_clamp_thermal_ceiling(&ctx->Dvfs, ctx->ThermalCeilingPct);
                }
            } else {
                for (uint32_t c = 0u; c < ctx->Dvfs.profile.cluster_count && c < APPLE_DVFS_MAX_CLUSTERS; c++) {
                    uint32_t restorePct = ctx->SavedPerfPct[c];
                    if (restorePct < 100u) {
                        /* Immediate wake turbo boost (governor decays smoothly once idle) */
                        restorePct = 100u;
                    }
                    (void)apple_dvfs_set_cluster_perf_pct(&ctx->Dvfs, c, restorePct);
                }
                apple_dvfs_util_tracker_init(&ctx->UtilTracker);
            }
        }
        KeReleaseSpinLock(&ctx->DvfsLock, oldIrql);

        ctx->LastGovQpc = KeQueryPerformanceCounter(&ctx->QpcFreq);
        if (InterlockedCompareExchange(&ctx->InD0, 0, 0) != 0 && ctx->TurboTimer != NULL) {
            WdfTimerStart(ctx->TurboTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_PEP_GOVERNOR_PERIOD_MS));
        }
    }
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
    ctx->ThermalCeilingPct = 100u;

    /* Probe EL2 CPPC v3 magic register @ 0xF4009038 ("CPPC"). When present, Windows 11
     * ACPI _CPC Rev 3 + EL2 hv_win_cppc own CLUSTER_PSTATE exclusively (0.60..3.49 GHz). */
    ctx->El2CppcActive = ApplePepProbeEl2Cppc();

    apple_dvfs_mmio_ops_t ops;
    RtlZeroMemory(&ops, sizeof(ops));
    ops.read64      = ApplePepMmioRead64;
    ops.write64     = ApplePepMmioWrite64;
    ops.udelay      = ApplePepUdelay;
    ops.ctx         = ctx;
    ops.region_size = ApplePepMmioRegionSize;

    /* When EL2 CPPC v3 is active, attach passively without forcing P-state changes at boot.
     * In legacy fallback mode, initialize all clusters (warm-attaching if m1n1 already
     * enabled APSC, using expanded 0x80000 0x440F8/0x78000 span when mapped, staying safe
     * on 0x40000 apertures, and safely degrading if MmioCount == 0). */
    apple_dvfs_status_t dvfsSt = ctx->El2CppcActive
                                     ? apple_dvfs_init_passive(&ctx->Dvfs, ctx->SocId, &ops)
                                     : apple_dvfs_init(&ctx->Dvfs, ctx->SocId, &ops);
    if (dvfsSt != APPLE_DVFS_OK) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    apple_dvfs_util_tracker_init(&ctx->UtilTracker);
    for (uint32_t c = 0u; c < APPLE_DVFS_MAX_CLUSTERS; c++) {
        ctx->SavedPerfPct[c] = 100u;
    }

    if (!ctx->El2CppcActive && ctx->ZwQuerySystemInfo == NULL) {
        UNICODE_STRING routineName;
        RtlInitUnicodeString(&routineName, L"ZwQuerySystemInformation");
        ctx->ZwQuerySystemInfo =
            (PFN_APPLE_ZW_QUERY_SYSTEM_INFO)MmGetSystemRoutineAddress(&routineName);
    }

    (void)InterlockedExchangePointer((volatile PVOID *)&g_ActivePepCtx, ctx);

    /* Intentionally do NOT call PoFxRegisterPlugin: Windows 11 inbox ACPI PPM drives
     * _CPC Rev 3 (0xF4009000) and _LPI idle states directly, and a Demand-Start PEP
     * plugin would fail with STATUS_INVALID_PARAMETER or override ACPI _CPC / _LPI. */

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

    if (ctx->TurboTimer != NULL &&
        InterlockedCompareExchange(&ctx->StandbyFloorActive, 0, 0) == 0) {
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
    ctx->El2CppcActive = FALSE;
    ctx->ThermalCeilingPct = 100u;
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
    ctx->El2CppcActive = FALSE;
    ctx->ThermalCeilingPct = 100u;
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
                if (wcsstr(cur, L"APPL0006") != NULL ||
                    wcsstr(cur, L"APP08132") != NULL ||
                    wcsstr(cur, L"APP06040") != NULL ||
                    wcsstr(cur, L"APPL6040_PWR") != NULL ||
                    wcsstr(cur, L"APP06041") != NULL) {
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

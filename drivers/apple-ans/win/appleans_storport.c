/* SPDX-License-Identifier: MIT */
/*
 * appleans_storport.c - Multi-SoC Apple ANS2 NVMe Windows 11 ARM64 StorPort miniport.
 *
 * Supports:
 *   - Apple M4 / M4 Pro / M4 Max (T8132 / T6040 / T6041): unified reg[9] BAR
 *     (0x60000 bytes for NVMe + Linear-SQ + NVMMU; reg[3] is avoided because live
 *     M4 silicon bus-faults on reg[3]), SARTv3, RTKit v11/v12, 1 TB 42-bit DMA
 *     window, and M4 IOQ workaround (0x1200/0x1208).
 *   - Apple M2 / M2 Pro / M2 Max (T8112 / T6020 / T6021): unified BAR, SARTv3.
 *   - Apple M1 (T8103): unified BAR, SARTv2, proven 3.4 GB/s linear-SQ design.
 */

#include "appleans_storport.h"

#if defined(_MSC_VER) && defined(_M_ARM64)
#include <intrin.h>
#pragma intrinsic(__hvc)
#endif

/* Live bring-up diagnostic breadcrumb ("ANSD" = 0x414E5344) for instant RAM inspection.
 * [0..15] match docs/TESTING_AND_DIAGNOSTICS.md; [16..23] expose Wave 2 perf counters. */
volatile ULONG g_ans_diag[ANS_DIAG_WORDS] = { 0x414E5344u };

/* Forward declarations for internal lifecycle helpers */
static BOOLEAN sp_hw_init_hw(PAPPLE_ANS_ADAPTER a);
static VOID    sp_fence_quiesce_locked(PAPPLE_ANS_ADAPTER a);
static BOOLEAN sp_publish_ready_locked(PAPPLE_ANS_ADAPTER a);
static BOOLEAN sp_hw_shutdown_hw(PAPPLE_ANS_ADAPTER a, BOOLEAN terminal_shutdown);
static BOOLEAN sp_reset_controller(PAPPLE_ANS_ADAPTER a);
static VOID    sp_retire_all_slots(PAPPLE_ANS_ADAPTER a, UCHAR srb_status);
static VOID    sp_handle_fatal_fault_locked(PAPPLE_ANS_ADAPTER a);

/* ==========================================================================
 * Core MMIO & RTKit DMA Allocator Callbacks
 * ========================================================================== */

static uint32_t sp_mmio_read32(void *ctx, ans_mmio_bank_t bank, uint32_t offset)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)ctx;
    if ((unsigned)bank >= ANS_BANK_COUNT || !a->Banks[bank]) {
        return 0xffffffffu;
    }
    return StorPortReadRegisterUlong(a, (PULONG)(a->Banks[bank] + offset));
}

static void sp_mmio_write32(void *ctx, ans_mmio_bank_t bank, uint32_t offset, uint32_t value)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)ctx;
    if ((unsigned)bank >= ANS_BANK_COUNT || !a->Banks[bank]) {
        return;
    }
    StorPortWriteRegisterUlong(a, (PULONG)(a->Banks[bank] + offset), value);
}

static uint64_t sp_mmio_read64(void *ctx, ans_mmio_bank_t bank, uint32_t offset)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)ctx;
    if ((unsigned)bank >= ANS_BANK_COUNT || !a->Banks[bank]) {
        return UINT64_MAX;
    }
    return StorPortReadRegisterUlong64(a, (PULONG64)(a->Banks[bank] + offset));
}

static void sp_mmio_write64(void *ctx, ans_mmio_bank_t bank, uint32_t offset, uint64_t value)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)ctx;
    if ((unsigned)bank >= ANS_BANK_COUNT || !a->Banks[bank]) {
        return;
    }
    if (bank == ANS_BANK_MBOX) {
        /* ASC mailbox A2I_SEND0/SEND1 are true 64-bit FIFO registers */
        StorPortWriteRegisterUlong64(a, (PULONG64)(a->Banks[bank] + offset), value);
    } else {
        /* NVMe/NVMMU 64-bit registers use lo-then-hi 32-bit writes (NVMe spec & m1n1) */
        StorPortWriteRegisterUlong(a, (PULONG)(a->Banks[bank] + offset),
                                   (ULONG)(value & 0xffffffffu));
        StorPortWriteRegisterUlong(a, (PULONG)(a->Banks[bank] + offset + 4u),
                                   (ULONG)(value >> 32));
    }
}

static void sp_mmio_barrier(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
#if defined(_M_ARM64) && defined(_ARM64_BARRIER_SY)
    __dsb(_ARM64_BARRIER_SY);
#else
    MemoryBarrier();
#endif
}

static void sp_dma_wmb(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
#if defined(_M_ARM64) && defined(_ARM64_BARRIER_OSHST)
    __dmb(_ARM64_BARRIER_OSHST);
#elif defined(_M_ARM64) && defined(_ARM64_BARRIER_ST)
    __dsb(_ARM64_BARRIER_ST);
#else
    MemoryBarrier();
#endif
}

static void sp_dma_rmb(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
#if defined(_M_ARM64) && defined(_ARM64_BARRIER_OSHLD)
    __dmb(_ARM64_BARRIER_OSHLD);
#elif defined(_M_ARM64) && defined(_ARM64_BARRIER_LD)
    __dsb(_ARM64_BARRIER_LD);
#else
    MemoryBarrier();
#endif
}

static void sp_mmio_stall(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    StorPortStallExecution(us);
}

static inline LONG sp_load_acquire32(volatile LONG *ptr)
{
#if defined(__clang__) || defined(__GNUC__)
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
#else
    return ReadAcquire(ptr);
#endif
}

static inline VOID sp_store_release32(volatile LONG *ptr, LONG val)
{
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(ptr, val, __ATOMIC_RELEASE);
#else
    WriteRelease(ptr, val);
#endif
}

static uint64_t sp_atomic_load64(const volatile uint64_t *ptr)
{
#if defined(__clang__) || defined(__GNUC__)
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
#else
    return (uint64_t)ReadAcquire64((volatile LONG64 *)ptr);
#endif
}

static void sp_atomic_or64(volatile uint64_t *ptr, uint64_t mask)
{
    (void)InterlockedOr64((volatile LONG64 *)ptr, (LONG64)mask);
}

static void sp_atomic_and64(volatile uint64_t *ptr, uint64_t mask)
{
    (void)InterlockedAnd64((volatile LONG64 *)ptr, (LONG64)mask);
}

static const ans_mmio_ops_t g_sp_mmio_ops = {
    .read32        = sp_mmio_read32,
    .write32       = sp_mmio_write32,
    .read64        = sp_mmio_read64,
    .write64       = sp_mmio_write64,
    .barrier       = sp_mmio_barrier,
    .stall_us      = sp_mmio_stall,
    .dma_wmb       = sp_dma_wmb,
    .dma_rmb       = sp_dma_rmb,
    .atomic_load64 = sp_atomic_load64,
    .atomic_or64   = sp_atomic_or64,
    .atomic_and64  = sp_atomic_and64,
    .atomic_inc64  = NULL, /* Submit/complete stats are serialized by StartIoLock/InterruptLock on separate 128 B lines */
};

static void *sp_rtkit_alloc_dma(void *ctx, uint64_t size, uint64_t *pa_out)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)ctx;
    if (!a || !pa_out || size == 0 || size > APPLE_ANS_RTKIT_POOL_BYTES) {
        return NULL;
    }

    ULONG aligned = (ULONG)((size + (ANS_QUEUE_ALIGN - 1ULL)) & ~(ANS_QUEUE_ALIGN - 1ULL));
    if (a->RtkitPoolUsed + aligned > APPLE_ANS_RTKIT_POOL_BYTES) {
        return NULL;
    }

    PUCHAR va = a->RtkitPoolVa + a->RtkitPoolUsed;
    ULONGLONG pa = a->RtkitPoolPa + a->RtkitPoolUsed;
    a->RtkitPoolUsed += aligned;

    *pa_out = pa;
    return va;
}

static void sp_rtkit_free_dma(void *ctx, void *va, uint64_t pa, uint64_t size)
{
    /* Owned by StorPort contiguous common buffer; reclaimed when adapter stops */
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(va);
    UNREFERENCED_PARAMETER(pa);
    UNREFERENCED_PARAMETER(size);
}

static const ans_rtkit_alloc_ops_t g_sp_rtkit_alloc = {
    .alloc_dma = sp_rtkit_alloc_dma,
    .free_dma  = sp_rtkit_free_dma,
};

/* ==========================================================================
 * Helpers: Registry Reading, Physical Contiguity Check & SRB Completion
 * ========================================================================== */

static BOOLEAN sp_read_reg_u32(PAPPLE_ANS_ADAPTER a, const char *name, ULONG *value_out)
{
    ULONG alloc_len = sizeof(ULONG);
    PUCHAR reg_buf = StorPortAllocateRegistryBuffer(a, &alloc_len);
    if (!reg_buf || alloc_len < sizeof(ULONG)) {
        if (reg_buf) {
            StorPortFreeRegistryBuffer(a, reg_buf);
        }
        return FALSE;
    }

    BOOLEAN ok = FALSE;
    ULONG len = alloc_len;
    if (StorPortRegistryRead(a, (PUCHAR)name, 0, MINIPORT_REG_DWORD, reg_buf, &len) &&
        len >= sizeof(ULONG)) {
        ok = TRUE;
    } else {
        len = alloc_len;
        if (StorPortRegistryRead(a, (PUCHAR)name, 1, MINIPORT_REG_DWORD, reg_buf, &len) &&
            len >= sizeof(ULONG)) {
            ok = TRUE;
        }
    }

    if (ok) {
        ULONG val = 0;
        RtlCopyMemory(&val, reg_buf, sizeof(ULONG));
        *value_out = val;
    }

    StorPortFreeRegistryBuffer(a, reg_buf);
    return ok;
}

static VOID sp_write_reg_u32(PAPPLE_ANS_ADAPTER a, const char *name, ULONG value)
{
    ULONG alloc_len = sizeof(ULONG);
    PUCHAR reg_buf = StorPortAllocateRegistryBuffer(a, &alloc_len);
    if (!reg_buf || alloc_len < sizeof(ULONG)) {
        if (reg_buf) {
            StorPortFreeRegistryBuffer(a, reg_buf);
        }
        return;
    }

    RtlCopyMemory(reg_buf, &value, sizeof(ULONG));
    (void)StorPortRegistryWrite(a, (PUCHAR)name, 1u, MINIPORT_REG_DWORD,
                                reg_buf, sizeof(ULONG));
    StorPortFreeRegistryBuffer(a, reg_buf);
}

static BOOLEAN sp_span_to_pa(PAPPLE_ANS_ADAPTER a, PUCHAR va, ULONG bytes, ULONGLONG *pa_out)
{
    if (!va || !pa_out || bytes == 0u) {
        return FALSE;
    }

    ULONG contig = 0;
    STOR_PHYSICAL_ADDRESS ipa0 = StorPortGetPhysicalAddress(a, NULL, va, &contig);
    if (!ipa0.QuadPart) {
        return FALSE;
    }

    /*
     * On Windows 11 ARM64, StorPortGetPhysicalAddress(..., Srb == NULL, ...) returns
     * contig == ALIGN_UP(SrbExtensionSize, 8) for contiguous common buffers rather than
     * the full allocation span. Physical contiguity can only break at 4 KiB page
     * boundaries, so verify every 4 KiB page across [va, va + bytes).
     */
    ULONG first_rem = ANS_PRP_PAGE_SIZE - (ULONG)((ULONG_PTR)va & ANS_PRP_PAGE_MASK);
    for (ULONG off = first_rem; off < bytes; off += ANS_PRP_PAGE_SIZE) {
        ULONG c2 = 0;
        STOR_PHYSICAL_ADDRESS ipa_i = StorPortGetPhysicalAddress(a, NULL, va + off, &c2);
        if (!ipa_i.QuadPart ||
            (ULONGLONG)ipa_i.QuadPart != (ULONGLONG)ipa0.QuadPart + (ULONGLONG)off) {
            return FALSE;
        }
    }

    return ans_ipa_to_pa(&a->DmaMap, (uint64_t)ipa0.QuadPart, bytes, pa_out) ? TRUE : FALSE;
}

static BOOLEAN sp_is_faulting_m4_reg3(ULONGLONG phys_base)
{
    /* Live Apple M4 (T8132) / M4 Pro-Max (T6040/T6041) hardware bus-faults
     * (EL2 Data Abort / EL1 SError) on reg[3]; only unified reg[9] is valid. */
    return (phys_base == 0x485CC0000ULL || phys_base == 0x40DCC0000ULL) ? TRUE : FALSE;
}

static PVOID sp_map_mmio(PAPPLE_ANS_ADAPTER a, PPORT_CONFIGURATION_INFORMATION cfg,
                         const ACCESS_RANGE *r)
{
    PVOID va = StorPortGetDeviceBase(a, cfg->AdapterInterfaceType, cfg->SystemIoBusNumber,
                                     r->RangeStart, r->RangeLength, FALSE);
    if (!va && cfg->AdapterInterfaceType != PNPBus) {
        va = StorPortGetDeviceBase(a, PNPBus, cfg->SystemIoBusNumber,
                                   r->RangeStart, r->RangeLength, FALSE);
    }
    if (!va && cfg->AdapterInterfaceType != Internal) {
        va = StorPortGetDeviceBase(a, Internal, cfg->SystemIoBusNumber,
                                   r->RangeStart, r->RangeLength, FALSE);
    }
    return va;
}

static VOID sp_unmap_banks(PAPPLE_ANS_ADAPTER a)
{
    if (a->CommonBuffer) {
        ULONG cb_bytes = a->CommonBufferBytes ? a->CommonBufferBytes : APPLE_ANS_COMMON_BYTES;
        StorPortFreeContiguousMemorySpecifyCache(a, a->CommonBuffer, cb_bytes, MmCached);
        a->CommonBuffer = NULL;
        a->CommonBufferBytes = 0u;
    }
    a->IdentifyCtrlVa = NULL;
    a->IdentifyCtrlPa = 0ULL;
    a->IdentifyNsVa   = NULL;
    a->IdentifyNsPa   = 0ULL;
    a->RtkitPoolVa    = NULL;
    a->RtkitPoolPa    = 0ULL;
    a->RtkitPoolUsed  = 0u;
    for (unsigned q = 0u; q < ANS_TOTAL_QUEUES; q++) {
        a->Ctrl.q[q].sq  = NULL;
        a->Ctrl.q[q].cq  = NULL;
        a->Ctrl.q[q].tcb = NULL;
    }
    for (unsigned i = 0u; i < ANS_IO_QUEUE_DEPTH; i++) {
        a->IoQueues[0].PrpListVa[i] = NULL;
        a->IoQueues[0].PrpListPa[i] = 0ULL;
    }
    for (unsigned i = 0; i < ANS_BANK_COUNT; i++) {
        if (a->BankOwned[i] && a->Banks[i]) {
            StorPortFreeDeviceBase(a, a->Banks[i]);
        }
        a->Banks[i] = NULL;
        a->BankMapped[i] = FALSE;
        a->BankOwned[i] = FALSE;
    }
}

static VOID sp_complete_srb(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb,
                            UCHAR srb_status, UCHAR scsi_status, ULONG xfer_len)
{
    srb->SrbStatus = srb_status;
    srb->ScsiStatus = scsi_status;
    srb->DataTransferLength = xfer_len;
    StorPortNotification(RequestComplete, a, srb);
}

static VOID sp_complete_sense(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb,
                              UCHAR key, UCHAR asc, UCHAR ascq)
{
    a->SenseKey = key;
    a->SenseAsc = asc;
    a->SenseAscq = ascq;

    UCHAR status = SRB_STATUS_ERROR;
    if (!(srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE) &&
        srb->SenseInfoBuffer && srb->SenseInfoBufferLength >= 18u) {
        PUCHAR sb = (PUCHAR)srb->SenseInfoBuffer;
        RtlZeroMemory(sb, 18u);
        sb[0]  = 0x70u; /* Current errors, fixed format */
        sb[2]  = key;
        sb[7]  = 10u;
        sb[12] = asc;
        sb[13] = ascq;
        status |= SRB_STATUS_AUTOSENSE_VALID;
    }

    sp_complete_srb(a, srb, status, SCSISTAT_CHECK_CONDITION, 0);
}

static VOID sp_retire_all_slots(PAPPLE_ANS_ADAPTER a, UCHAR srb_status)
{
    a->ShuttingDown = FALSE;
    a->TimerFastArmed = FALSE;

    if (a->ShutdownSrb) {
        PSCSI_REQUEST_BLOCK sh_srb = a->ShutdownSrb;
        a->ShutdownSrb = NULL;
        sp_complete_srb(a, sh_srb, srb_status, SCSISTAT_GOOD, 0);
    }

    PAPPLE_ANS_IO_QUEUE q_ctx = &a->IoQueues[0];
    for (unsigned tag = 0; tag < ANS_IO_QUEUE_DEPTH; tag++) {
        if (q_ctx->Slots[tag].Srb != NULL &&
            InterlockedCompareExchange(&q_ctx->Slots[tag].Busy, 2, 1) == 1) {
            PSCSI_REQUEST_BLOCK srb = q_ctx->Slots[tag].Srb;
            q_ctx->Slots[tag].Srb           = NULL;
            q_ctx->Slots[tag].IsWrite       = FALSE;
            q_ctx->Slots[tag].IsShutdown    = FALSE;
            q_ctx->Slots[tag].TransferBytes = 0u;
            sp_store_release32(&q_ctx->Slots[tag].Busy, 0);
            if (srb) {
                sp_complete_srb(a, srb, srb_status, SCSISTAT_GOOD, 0);
            }
        }
    }
}

static VOID sp_handle_fatal_fault_locked(PAPPLE_ANS_ADAPTER a)
{
    /* NEVER call RequestTimerCall at DIRQL under InterruptLock: a->Ready = FALSE +
     * AdapterReady = 0 + Ctrl.faulted = true causes AppleAnsMboxTimer to exit cleanly
     * without re-arming. */
    a->Ready = FALSE;
    sp_store_release32(&a->AdapterReady, 0);
    a->Ctrl.faulted = true;
    a->ShuttingDown = FALSE;
    a->TimerFastArmed = FALSE;
    MemoryBarrier();
    sp_retire_all_slots(a, SRB_STATUS_ERROR);
}

static BOOLEAN sp_alloc_free_io_tag(PAPPLE_ANS_ADAPTER a, PAPPLE_ANS_IO_QUEUE q_ctx,
                                    uint32_t *tag_out)
{
    const ans_nvme_queue_t *hwq = &a->Ctrl.q[q_ctx->QueueId];
    uint32_t max_tags = (hwq->depth > 1u) ? (hwq->depth - 1u) : 0u;
    if (max_tags > ANS_MAX_INFLIGHT_TAGS) {
        max_tags = ANS_MAX_INFLIGHT_TAGS;
    }
    uint64_t valid_mask = (max_tags >= 64u) ? UINT64_MAX : ((1ULL << max_tags) - 1ULL);
    uint64_t cur_mask   = sp_atomic_load64(&hwq->outstanding_mask);
    uint64_t candidates = (~cur_mask) & valid_mask;

    while (candidates != 0ULL) {
        uint32_t tag = ans_ctz64(candidates);
        if (InterlockedCompareExchange(&q_ctx->Slots[tag].Busy, 1, 0) == 0) {
            *tag_out = tag;
            return TRUE;
        }
        candidates &= ~(1ULL << tag);
    }
    return FALSE;
}

static ans_nvme_status_t sp_submit_io_sqe(PAPPLE_ANS_ADAPTER a, PAPPLE_ANS_IO_QUEUE q_ctx,
                                          uint32_t tag, const ans_nvme_sqe_t *sqe,
                                          uint8_t dma_flags)
{
    if (sp_load_acquire32(&a->AdapterReady) == 0) {
        return ANS_NVME_STATE;
    }

    /* Lock-free SQE + NVMMU TCB preparation (zero InterruptLock hold) */
    ans_nvme_status_t st = ans_nvme_prepare_sqe(&a->Ctrl, q_ctx->QueueId, tag, sqe, dma_flags);
    if (st != ANS_NVME_OK) {
        return st;
    }

    /* Synchronize ONLY the 32-bit LIN_ISQ_DB (0x24910) doorbell write with InterruptLock
     * (~50 ns) to prevent the Apple ANS2 silicon missed-IRQ erratum when LIN_ISQ_DB races
     * concurrently with ISR NVMMU_TCB_INVAL (0x28118) / ICQ_HD (0x100C). */
    STOR_LOCK_HANDLE lock;
    RtlZeroMemory(&lock, sizeof(lock));
    StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
    if (a->Ready && !a->Ctrl.faulted) {
        st = ans_nvme_ring_sq_db(&a->Ctrl, q_ctx->QueueId, tag);
    } else {
        st = ANS_NVME_STATE;
    }
    StorPortReleaseSpinLock(a, &lock);
    return st;
}

static BOOLEAN sp_submit_flush_locked(PAPPLE_ANS_ADAPTER a, PAPPLE_ANS_IO_QUEUE q_ctx,
                                      PSCSI_REQUEST_BLOCK srb, BOOLEAN is_shutdown,
                                      PBOOLEAN arm_fast_timer_out)
{
    uint32_t tag = 0;
    if (!sp_alloc_free_io_tag(a, q_ctx, &tag)) {
        (void)StorPortDeviceBusy(a, srb->PathId, srb->TargetId, srb->Lun, 1u);
        sp_complete_srb(a, srb, SRB_STATUS_BUSY, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    ans_nvme_sqe_t sqe;
    ans_nvme_build_flush_sqe(&sqe, a->Namespace.nsid);

    BOOLEAN was_idle = (!a->IrqSeen && !a->TimerFastArmed)
                           ? (ans_nvme_total_outstanding(&a->Ctrl) == 0ULL)
                           : FALSE;

    q_ctx->Slots[tag].IsWrite       = FALSE;
    q_ctx->Slots[tag].IsShutdown    = is_shutdown;
    q_ctx->Slots[tag].TransferBytes = 0;
    if (is_shutdown) {
        a->ShuttingDown = TRUE;
    }
    MemoryBarrier();
    q_ctx->Slots[tag].Srb           = srb;
    MemoryBarrier();

    ans_nvme_status_t sub_st = sp_submit_io_sqe(a, q_ctx, tag, &sqe, ANS_DMA_NONE);
    if (sub_st != ANS_NVME_OK) {
        if (InterlockedCompareExchange(&q_ctx->Slots[tag].Busy, 2, 1) == 1) {
            q_ctx->Slots[tag].Srb           = NULL;
            q_ctx->Slots[tag].IsWrite       = FALSE;
            q_ctx->Slots[tag].IsShutdown    = FALSE;
            q_ctx->Slots[tag].TransferBytes = 0u;
            sp_store_release32(&q_ctx->Slots[tag].Busy, 0);
            if (is_shutdown) {
                a->ShuttingDown = FALSE;
            }
            sp_complete_srb(a, srb, SRB_STATUS_ERROR, SCSISTAT_GOOD, 0);
        }
    } else if (was_idle && !a->IrqSeen && !a->TimerFastArmed && !is_shutdown) {
        if (arm_fast_timer_out) {
            *arm_fast_timer_out = TRUE;
        }
    }
    return TRUE;
}

/* ==========================================================================
 * CQE Completion Callback & Shutdown DPC
 * ========================================================================== */

static void sp_on_io_cqe(void *cb_ctx, const ans_nvme_cqe_t *cqe)
{
    PAPPLE_ANS_IO_QUEUE q_ctx = (PAPPLE_ANS_IO_QUEUE)cb_ctx;
    PAPPLE_ANS_ADAPTER a = q_ctx ? q_ctx->Adapter : NULL;
    uint16_t tag = ans_cqe_tag(cqe);
    if (!a || tag >= ANS_IO_QUEUE_DEPTH ||
        sp_load_acquire32(&q_ctx->Slots[tag].Busy) != 1 ||
        !q_ctx->Slots[tag].Srb) {
        return;
    }

    uint16_t status = ans_cqe_status(cqe);
    BOOLEAN ok = ((status & 0x7ffu) == 0u);
    PSCSI_REQUEST_BLOCK srb = q_ctx->Slots[tag].Srb;
    ULONG xfer = q_ctx->Slots[tag].TransferBytes;
    BOOLEAN is_shutdown = q_ctx->Slots[tag].IsShutdown;

    /* Clear slot payload and release Busy ownership with a single store-release */
    q_ctx->Slots[tag].IsWrite       = FALSE;
    q_ctx->Slots[tag].IsShutdown    = FALSE;
    q_ctx->Slots[tag].Srb           = NULL;
    q_ctx->Slots[tag].TransferBytes = 0u;
    sp_store_release32(&q_ctx->Slots[tag].Busy, 0);

    if (is_shutdown) {
        a->ShutdownFlushOk = ok;
        if (sp_load_acquire32(&a->DpcReady) != 0) {
            /* Defer CC.SHN=1 polling to ShutdownDpc without pinning an I/O tag */
            a->ShutdownSrb = srb;
            if (StorPortIssueDpc(a, &a->ShutdownDpc, NULL, NULL)) {
                return;
            }
            a->ShutdownSrb = NULL;
        }
        /* Synchronous fallback when passive init DPC is unavailable or failed to queue */
        sp_fence_quiesce_locked(a);
        BOOLEAN stopped = sp_hw_shutdown_hw(a, TRUE);
        sp_complete_srb(a, srb, (ok && stopped) ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR,
                        SCSISTAT_GOOD, 0);
        return;
    }

    /* Complete directly via StorPortNotification(RequestComplete): StorPort natively
     * defers IRP completion out of HwInterrupt to its own completion DPC, avoiding the
     * double-DPC hop and extra InterruptLock acquisitions of a miniport completion DPC. */
    if (ok) {
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, xfer);
        return;
    }

    a->CmdErrCount++;
    ans_scsi_sense_t sense = ans_scsi_nvme_status_to_sense(status);
    sp_complete_sense(a, srb, sense.key, sense.asc, sense.ascq);
}

_Use_decl_annotations_
VOID AppleAnsShutdownDpc(PSTOR_DPC Dpc, PVOID HwDeviceExtension,
                         PVOID SystemArgument1, PVOID SystemArgument2)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)HwDeviceExtension;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    STOR_LOCK_HANDLE lock;
    RtlZeroMemory(&lock, sizeof(lock));
    StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);

    PSCSI_REQUEST_BLOCK srb = a->ShutdownSrb;
    BOOLEAN flushed = a->ShutdownFlushOk;
    if (srb) {
        a->ShutdownSrb = NULL;
        sp_fence_quiesce_locked(a);
    }

    StorPortReleaseSpinLock(a, &lock);

    if (srb) {
        /* Cancel watchdog timer OUTSIDE InterruptLock (at DISPATCH_LEVEL) */
        StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);
        /* Execute multi-ms CC.SHN=1 + RTKit quiesce polling OUTSIDE InterruptLock */
        BOOLEAN stopped = sp_hw_shutdown_hw(a, TRUE);
        sp_complete_srb(a, srb, (flushed && stopped) ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR,
                        SCSISTAT_GOOD, 0);
    }
}

/* ==========================================================================
 * DriverEntry
 * ========================================================================== */

_Use_decl_annotations_
ULONG DriverEntry(PVOID DriverObject, PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA init;
    RtlZeroMemory(&init, sizeof(init));

    init.HwInitializationDataSize = sizeof(init);
    init.AdapterInterfaceType     = PNPBus;
    init.FeatureSupport           = STOR_FEATURE_SET_ADAPTER_INTERFACE_TYPE |
                                    STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT;
#pragma warning(suppress:4152)
    init.HwFindAdapter            = AppleAnsFindAdapter;
    init.HwInitialize             = AppleAnsInitialize;
    init.HwBuildIo                = AppleAnsBuildIo;
    init.HwStartIo                = AppleAnsStartIo;
    init.HwInterrupt              = AppleAnsInterrupt;
    init.HwResetBus               = AppleAnsResetBus;
    init.HwAdapterControl         = AppleAnsAdapterControl;
    init.DeviceExtensionSize      = sizeof(APPLE_ANS_ADAPTER);
    init.SrbExtensionSize         = sizeof(APPLE_ANS_SRB);
    init.NumberOfAccessRanges     = APPLE_ANS_MAX_ACCESS_RANGES;
    init.MapBuffers               = STOR_MAP_NON_READ_WRITE_BUFFERS;
    init.NeedPhysicalAddresses    = TRUE;
    init.TaggedQueuing            = TRUE;
    init.AutoRequestSense         = TRUE;
    init.MultipleRequestPerLu     = TRUE;

    g_ans_diag[1]++;
    ULONG sp_st = StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
    g_ans_diag[2] = sp_st;
    return sp_st;
}

/* ==========================================================================
 * HwFindAdapter - ACPI MMIO & SoC Profile Discovery
 * ========================================================================== */

_Use_decl_annotations_
ULONG AppleAnsFindAdapter(PVOID DeviceExtension, PVOID HwContext,
                          PVOID BusInformation, PCHAR ArgumentString,
                          PPORT_CONFIGURATION_INFORMATION ConfigInfo,
                          PBOOLEAN Reserved3)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(Reserved3);

    g_ans_diag[3]++;
    g_ans_diag[4] = (ULONG)ConfigInfo->AdapterInterfaceType;
    g_ans_diag[5] = ConfigInfo->NumberOfAccessRanges;

    if (ConfigInfo->Length < sizeof(*ConfigInfo) || ConfigInfo->DumpMode != 0 ||
        ConfigInfo->AccessRanges == NULL || ConfigInfo->NumberOfAccessRanges < 2u) {
        g_ans_diag[7] = 1u;
        return SP_RETURN_NOT_FOUND;
    }

    RtlZeroMemory(a, sizeof(*a));
    a->Signature = APPLE_ANS_SIGNATURE;

    PACCESS_RANGE ranges = *ConfigInfo->AccessRanges;
    ULONG raw_ranges = ConfigInfo->NumberOfAccessRanges;
    /* StorPort initializes NumberOfAccessRanges to HW_INITIALIZATION_DATA.NumberOfAccessRanges
     * (5) and leaves unused trailing slots with RangeLength == 0. Count only populated ranges. */
    ULONG n_ranges = 0u;
    for (ULONG i = 0u; i < raw_ranges; i++) {
        if (ranges[i].RangeLength == 0u) {
            break;
        }
        n_ranges++;
    }
    g_ans_diag[6] = n_ranges;
    if (n_ranges < 2u) {
        g_ans_diag[7] = 2u;
        return SP_RETURN_NOT_FOUND;
    }

    /* Determine SoC profile from ACPI _DSD / registry ChipId, ArgumentString, or BAR0 base */
    const ans_soc_profile_t *profile = NULL;
    ULONG reg_val = 0;

    if (sp_read_reg_u32(a, "ChipId", &reg_val) && reg_val != 0) {
        a->ChipIdOverride = reg_val;
        profile = ans_soc_lookup_chip_id(reg_val);
    }
    if (!profile && ArgumentString && ArgumentString[0] != '\0') {
        profile = ans_soc_lookup_acpi_hwid(ArgumentString);
    }
    if (!profile) {
        profile = ans_soc_lookup_nvme_base((uint64_t)ranges[0].RangeStart.QuadPart);
        /* Distinguish M2 (T8112, 0x60000 BAR / SARTv3) from M1 (T8103, 0x40000 BAR / SARTv2)
         * when matched via generic ACPI\APPL0003 at shared BAR0 base 0x27BCC0000. */
        if (profile && profile->soc_id == ANS_SOC_T8103 && ranges[0].RangeLength >= 0x60000u) {
            profile = ans_soc_get_profile(ANS_SOC_T8112);
        }
    }
    if (!profile) {
        /* Default to M4 Max if split-BAR (>=4 ranges), else M1 unified */
        profile = (n_ranges >= 4u)
                      ? ans_soc_get_profile(ANS_SOC_T6041)
                      : ans_soc_get_profile(ANS_SOC_T8103);
    }

    a->Profile = profile;

    /*
     * Default to full 1:1 identity DMA spanning [dram_base, 1 << pa_bits) so any
     * RAM configuration (16/24/32/36/48/64/96/128 GiB) translates cleanly without
     * hitting a hard-coded RAM ceiling. Enable legacy low-IPA alias mapping only
     * when explicitly requested via EnableLowIpaAlias=1 (and not overridden by
     * DmaIdentityOnly=1).
     */
    ULONGLONG pa_limit = (profile->pa_bits < 64u) ? (1ULL << profile->pa_bits) : UINT64_MAX;
    ULONGLONG ram_span = (pa_limit > profile->dram_base) ? (pa_limit - profile->dram_base) : 0ULL;

    if (sp_read_reg_u32(a, "EnableLowIpaAlias", &reg_val) && reg_val != 0) {
        a->DmaMap = profile->default_dma_map;
    } else {
        ans_dma_map_init_identity(&a->DmaMap, profile->dram_base, ram_span, profile->pa_bits);
    }

    if (sp_read_reg_u32(a, "SartVersion", &reg_val) && reg_val != 0) {
        a->SartVersionOverride = reg_val;
    }
    if (sp_read_reg_u32(a, "DmaIdentityOnly", &reg_val) && reg_val != 0) {
        ans_dma_map_init_identity(&a->DmaMap, profile->dram_base, ram_span, profile->pa_bits);
    }
    if (sp_read_reg_u32(a, "AllowMultiNamespaceWrite", &reg_val) && reg_val != 0) {
        a->AllowMultiNsWrite = TRUE;
    }

    /*
     * Map ACPI MMIO regions:
     *   - 2-range layout (M1/M2 m1n1 handoff): [0]=NVMe+NVMMU, [1]=Mailbox (or ASC+Mbox)
     *   - 3-range layout (M4 unified reg[9]):  [0]=NVMe+NVMMU (0x60000), [1]=ASC+Mbox, [2]=SART
     *   - 4-range layout (Legacy 4-range):     [0]=NVMe, [1]=NVMMU (aliased to [0] on M4/unified),
     *                                          [2]=ASC+Mbox, [3]=SART
     *   - 5-range layout (Legacy 5-range):     [0]=NVMe, [1]=NVMMU (aliased to [0] on M4/unified),
     *                                          [2]=ASC, [3]=Mbox, [4]=SART
     */
    if (sp_is_faulting_m4_reg3((ULONGLONG)ranges[0].RangeStart.QuadPart)) {
        a->FailStage = 4u;
        goto fail;
    }

    if (n_ranges == 2u) {
        if (ranges[0].RangeLength < 0x28200u || ranges[1].RangeLength < 0x1000u) {
            a->FailStage = 5u;
            goto fail;
        }
        a->Banks[ANS_BANK_NVME] = sp_map_mmio(a, ConfigInfo, &ranges[0]);
        if (a->Banks[ANS_BANK_NVME]) {
            a->BankMapped[ANS_BANK_NVME] = TRUE;
            a->BankOwned[ANS_BANK_NVME]  = TRUE;
        }
        BOOLEAN r1_is_asc = (ranges[1].RangeLength >= ANS_ASC_MAILBOX_OFFSET + 0x1000u) &&
                            (((ULONGLONG)ranges[1].RangeStart.QuadPart & 0xFFFFULL) == 0ULL);
        if (r1_is_asc) {
            a->Banks[ANS_BANK_ASC] = sp_map_mmio(a, ConfigInfo, &ranges[1]);
            if (a->Banks[ANS_BANK_ASC]) {
                a->BankMapped[ANS_BANK_ASC] = TRUE;
                a->BankOwned[ANS_BANK_ASC]  = TRUE;
            }
            if (!a->Banks[ANS_BANK_NVME] || !a->Banks[ANS_BANK_ASC]) {
                a->FailStage = 5u;
                goto fail;
            }
            a->Banks[ANS_BANK_MBOX]      = a->Banks[ANS_BANK_ASC] + ANS_ASC_MAILBOX_OFFSET;
            a->BankMapped[ANS_BANK_MBOX] = TRUE;
        } else {
            a->Banks[ANS_BANK_MBOX] = sp_map_mmio(a, ConfigInfo, &ranges[1]);
            if (a->Banks[ANS_BANK_MBOX]) {
                a->BankMapped[ANS_BANK_MBOX] = TRUE;
                a->BankOwned[ANS_BANK_MBOX]  = TRUE;
            }
            if (!a->Banks[ANS_BANK_NVME] || !a->Banks[ANS_BANK_MBOX]) {
                a->FailStage = 5u;
                goto fail;
            }
        }
        a->Banks[ANS_BANK_NVMMU]      = a->Banks[ANS_BANK_NVME];
        a->BankMapped[ANS_BANK_NVMMU] = TRUE;
    } else if (n_ranges == 3u) {
        if (ranges[0].RangeLength < 0x28200u ||
            ranges[1].RangeLength < ANS_ASC_MAILBOX_OFFSET + 0x1000u ||
            ranges[2].RangeLength < 0x100u) {
            a->FailStage = 6u;
            goto fail;
        }
        a->Banks[ANS_BANK_NVME] = sp_map_mmio(a, ConfigInfo, &ranges[0]);
        if (a->Banks[ANS_BANK_NVME]) {
            a->BankMapped[ANS_BANK_NVME] = TRUE;
            a->BankOwned[ANS_BANK_NVME]  = TRUE;
        }
        a->Banks[ANS_BANK_ASC] = sp_map_mmio(a, ConfigInfo, &ranges[1]);
        if (a->Banks[ANS_BANK_ASC]) {
            a->BankMapped[ANS_BANK_ASC] = TRUE;
            a->BankOwned[ANS_BANK_ASC]  = TRUE;
        }
        a->Banks[ANS_BANK_SART] = sp_map_mmio(a, ConfigInfo, &ranges[2]);
        if (a->Banks[ANS_BANK_SART]) {
            a->BankMapped[ANS_BANK_SART] = TRUE;
            a->BankOwned[ANS_BANK_SART]  = TRUE;
        }
        if (!a->Banks[ANS_BANK_NVME] || !a->Banks[ANS_BANK_ASC] || !a->Banks[ANS_BANK_SART]) {
            a->FailStage = 6u;
            goto fail;
        }
        a->Banks[ANS_BANK_NVMMU]      = a->Banks[ANS_BANK_NVME];
        a->BankMapped[ANS_BANK_NVMMU] = TRUE;
        a->Banks[ANS_BANK_MBOX]       = a->Banks[ANS_BANK_ASC] + ANS_ASC_MAILBOX_OFFSET;
        a->BankMapped[ANS_BANK_MBOX]  = TRUE;
    } else if (n_ranges >= 4u) {
        BOOLEAN r1_faulting_m4 = sp_is_faulting_m4_reg3((ULONGLONG)ranges[1].RangeStart.QuadPart);
        BOOLEAN alias_nvmmu = r1_faulting_m4 ||
                              (ranges[1].RangeStart.QuadPart == ranges[0].RangeStart.QuadPart) ||
                              (a->Profile->nvme_layout == ANS_LAYOUT_UNIFIED);
        if (alias_nvmmu) {
            if (ranges[0].RangeLength < 0x28200u || ranges[2].RangeLength < 0x1000u) {
                a->FailStage = 6u;
                goto fail;
            }
        } else {
            if (ranges[0].RangeLength < 0x1400u || ranges[1].RangeLength < 0x28200u ||
                ranges[2].RangeLength < 0x1000u) {
                a->FailStage = 6u;
                goto fail;
            }
        }

        a->Banks[ANS_BANK_NVME] = sp_map_mmio(a, ConfigInfo, &ranges[0]);
        if (a->Banks[ANS_BANK_NVME]) {
            a->BankMapped[ANS_BANK_NVME] = TRUE;
            a->BankOwned[ANS_BANK_NVME]  = TRUE;
        }
        if (!alias_nvmmu) {
            a->Banks[ANS_BANK_NVMMU] = sp_map_mmio(a, ConfigInfo, &ranges[1]);
            if (a->Banks[ANS_BANK_NVMMU]) {
                a->BankMapped[ANS_BANK_NVMMU] = TRUE;
                a->BankOwned[ANS_BANK_NVMMU]  = TRUE;
            }
        }
        a->Banks[ANS_BANK_ASC] = sp_map_mmio(a, ConfigInfo, &ranges[2]);
        if (a->Banks[ANS_BANK_ASC]) {
            a->BankMapped[ANS_BANK_ASC] = TRUE;
            a->BankOwned[ANS_BANK_ASC]  = TRUE;
        }
        if (!a->Banks[ANS_BANK_NVME] || (!alias_nvmmu && !a->Banks[ANS_BANK_NVMMU]) ||
            !a->Banks[ANS_BANK_ASC]) {
            a->FailStage = 6u;
            goto fail;
        }
        if (alias_nvmmu) {
            a->Banks[ANS_BANK_NVMMU]      = a->Banks[ANS_BANK_NVME];
            a->BankMapped[ANS_BANK_NVMMU] = TRUE;
        }

        if (n_ranges >= 5u) {
            if (ranges[3].RangeLength < 0x1000u || ranges[4].RangeLength < 0x100u) {
                a->FailStage = 7u;
                goto fail;
            }
            a->Banks[ANS_BANK_MBOX] = sp_map_mmio(a, ConfigInfo, &ranges[3]);
            if (a->Banks[ANS_BANK_MBOX]) {
                a->BankMapped[ANS_BANK_MBOX] = TRUE;
                a->BankOwned[ANS_BANK_MBOX]  = TRUE;
            }
            a->Banks[ANS_BANK_SART] = sp_map_mmio(a, ConfigInfo, &ranges[4]);
            if (a->Banks[ANS_BANK_SART]) {
                a->BankMapped[ANS_BANK_SART] = TRUE;
                a->BankOwned[ANS_BANK_SART]  = TRUE;
            }
            if (!a->Banks[ANS_BANK_MBOX] || !a->Banks[ANS_BANK_SART]) {
                a->FailStage = 7u;
                goto fail;
            }
        } else {
            /* 4-range layout: Mailbox lives at ASC + 0x8000, SART at ranges[3] */
            if (ranges[2].RangeLength < ANS_ASC_MAILBOX_OFFSET + 0x1000u ||
                ranges[3].RangeLength < 0x100u) {
                a->FailStage = 8u;
                goto fail;
            }
            a->Banks[ANS_BANK_MBOX]      = a->Banks[ANS_BANK_ASC] + ANS_ASC_MAILBOX_OFFSET;
            a->BankMapped[ANS_BANK_MBOX] = TRUE;
            a->Banks[ANS_BANK_SART] = sp_map_mmio(a, ConfigInfo, &ranges[3]);
            if (a->Banks[ANS_BANK_SART]) {
                a->BankMapped[ANS_BANK_SART] = TRUE;
                a->BankOwned[ANS_BANK_SART]  = TRUE;
            }
            if (!a->Banks[ANS_BANK_SART]) {
                a->FailStage = 9u;
                goto fail;
            }
        }
    } else {
        a->FailStage = 4u;
        goto fail;
    }

    /* Allocate 64-bit cache-coherent contiguous DMA common buffer for Admin + single
     * ANS2 hardware I/O queue (SQ/CQ/TCB), 64 per-tag 4 KiB PRP lists, Identify, and
     * 256 KiB RTKit SART pool (~624 KiB total; avoids ~2.1 MiB unused queue waste). */
    const ULONG alloc_ioq = 1u;
    const ULONG common_bytes = APPLE_ANS_COMMON_BYTES;
    {
        PHYSICAL_ADDRESS low_addr;
        PHYSICAL_ADDRESS high_addr;
        PHYSICAL_ADDRESS boundary_addr;
        low_addr.QuadPart      = 0LL;
        high_addr.QuadPart     = (a->Profile->pa_bits >= 63u)
                                     ? 0x7FFFFFFFFFFFFFFFLL
                                     : (LONGLONG)((1ULL << a->Profile->pa_bits) - 1ULL);
        boundary_addr.QuadPart = 0LL;
        a->CommonBuffer        = NULL;

        ULONG alloc_st = StorPortAllocateContiguousMemorySpecifyCacheNode(
            a, common_bytes, low_addr, high_addr, boundary_addr,
            MmCached, MM_ANY_NODE_OK, &a->CommonBuffer);
        g_ans_diag[8] = alloc_st;
        if (alloc_st != STOR_STATUS_SUCCESS || !a->CommonBuffer) {
            a->FailStage = 10u;
            goto fail;
        }
        a->CommonBufferBytes = common_bytes;
        a->RequestedIoQueues = alloc_ioq;
        a->ActiveIoQueues    = 1u;
    }

    /* Configure StorPort adapter geometry & DMA capabilities */
    ConfigInfo->Dma64BitAddresses           = SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;
    ConfigInfo->MaximumTransferLength       = ANS_MAX_TRANSFER;           /* 512 KiB */
    ConfigInfo->NumberOfPhysicalBreaks      = ANS_MAX_DATA_PAGES - 1u;    /* 128 breaks (<= 129 SG pages, 512 KiB) */
    ConfigInfo->NumberOfBuses               = 1u;
    ConfigInfo->MaximumNumberOfTargets      = 1u;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1u;
    ConfigInfo->MaxNumberOfIO               = ANS_MAX_INFLIGHT_TAGS;      /* 63: native StorPort queueing above Q63 */
    ConfigInfo->MaxIOsPerLun                = ANS_MAX_INFLIGHT_TAGS;      /* 63: prevents SRB_STATUS_BUSY storms */
    ConfigInfo->ScatterGather               = TRUE;
    ConfigInfo->Master                      = TRUE;
    ConfigInfo->CachesData                  = TRUE; /* Ensure FLUSH & SHUTDOWN SRBs are sent */
    ConfigInfo->TaggedQueuing               = TRUE;
    ConfigInfo->MultipleRequestPerLu        = TRUE;
    ConfigInfo->AutoRequestSense            = TRUE;
    ConfigInfo->MapBuffers                  = STOR_MAP_NON_READ_WRITE_BUFFERS;
    ConfigInfo->AlignmentMask               = 3u;
    ConfigInfo->SynchronizationModel        = StorSynchronizeFullDuplex;

    /* Align the physically contiguous common buffer by its translated Host PA (not VA!)
     * because Windows 4 KiB pages only preserve low 12 bits between VA and PA, while
     * Apple ANS2 queues, NVMMU TCBs, and RTKit buffers require 16 KiB physical alignment. */
    ULONG base_contig = 0;
    STOR_PHYSICAL_ADDRESS base_ipa = StorPortGetPhysicalAddress(
        a, NULL, a->CommonBuffer, &base_contig);
    uint64_t base_pa = 0ULL;
    if (!base_ipa.QuadPart ||
        !ans_ipa_to_pa(&a->DmaMap, (uint64_t)base_ipa.QuadPart, 1u, &base_pa)) {
        a->FailStage = 11u;
        goto fail;
    }
    ULONGLONG pa_mis = base_pa & (ANS_QUEUE_ALIGN - 1ULL);
    ULONG_PTR pa_pad = pa_mis ? (ULONG_PTR)(ANS_QUEUE_ALIGN - pa_mis) : 0u;
    ULONG_PTR aligned = (ULONG_PTR)a->CommonBuffer + pa_pad;
    RtlZeroMemory((PVOID)aligned, common_bytes - ANS_QUEUE_ALIGN);

    const ULONG total_q_chunks = APPLE_ANS_QUEUE_CHUNKS;
    PUCHAR q_va[APPLE_ANS_QUEUE_CHUNKS];
    ULONGLONG q_pa[APPLE_ANS_QUEUE_CHUNKS];
    for (unsigned i = 0; i < total_q_chunks; i++) {
        q_va[i] = (PUCHAR)(aligned + (ULONG_PTR)i * ANS_QUEUE_ALIGN);
        if (!sp_span_to_pa(a, q_va[i], ANS_QUEUE_ALIGN, &q_pa[i]) ||
            (q_pa[i] & (ANS_QUEUE_ALIGN - 1ULL)) != 0) {
            a->FailStage = 11u + i;
            goto fail;
        }
    }

    PUCHAR prp_base = (PUCHAR)(aligned + (ULONG_PTR)total_q_chunks * ANS_QUEUE_ALIGN);
    {
        PAPPLE_ANS_IO_QUEUE q_ctx = &a->IoQueues[0];
        q_ctx->Adapter = a;
        q_ctx->QueueId = ANS_QUEUE_IO;

        for (unsigned i = 0; i < ANS_IO_QUEUE_DEPTH; i++) {
            q_ctx->PrpListVa[i] = prp_base + (ULONG_PTR)i * ANS_PRP_PAGE_SIZE;
            if (!sp_span_to_pa(a, q_ctx->PrpListVa[i], ANS_PRP_PAGE_SIZE, &q_ctx->PrpListPa[i]) ||
                (q_ctx->PrpListPa[i] & ANS_PRP_PAGE_MASK) != 0) {
                a->FailStage = 20u;
                goto fail;
            }
        }
    }

    /* Place 256 KiB RTKit SART pool immediately after the 64 PRP list pages
     * so RtkitPoolPa is guaranteed 16 KiB aligned (Identify 8 KiB sits at the tail). */
    a->RtkitPoolVa = prp_base + (ULONG_PTR)ANS_IO_QUEUE_DEPTH * ANS_PRP_PAGE_SIZE;
    if (!sp_span_to_pa(a, a->RtkitPoolVa, APPLE_ANS_RTKIT_POOL_BYTES, &a->RtkitPoolPa) ||
        (a->RtkitPoolPa & (ANS_QUEUE_ALIGN - 1ULL)) != 0ULL) {
        a->FailStage = 22u;
        goto fail;
    }
    a->RtkitPoolUsed = 0;

    PUCHAR id_base = a->RtkitPoolVa + APPLE_ANS_RTKIT_POOL_BYTES;
    a->IdentifyCtrlVa = id_base;
    a->IdentifyNsVa   = id_base + ANS_PRP_PAGE_SIZE;
    if (!sp_span_to_pa(a, a->IdentifyCtrlVa, ANS_PRP_PAGE_SIZE, &a->IdentifyCtrlPa) ||
        !sp_span_to_pa(a, a->IdentifyNsVa, ANS_PRP_PAGE_SIZE, &a->IdentifyNsPa)) {
        a->FailStage = 21u;
        goto fail;
    }

    ans_nvme_queue_t queues[ANS_TOTAL_QUEUES];
    RtlZeroMemory(queues, sizeof(queues));

    queues[ANS_QUEUE_ADMIN].sq     = (ans_nvme_sqe_t *)q_va[0];
    queues[ANS_QUEUE_ADMIN].cq     = (volatile ans_nvme_cqe_t *)q_va[1];
    queues[ANS_QUEUE_ADMIN].tcb    = (ans_nvmmu_tcb_t *)q_va[2];
    queues[ANS_QUEUE_ADMIN].sq_pa  = q_pa[0];
    queues[ANS_QUEUE_ADMIN].cq_pa  = q_pa[1];
    queues[ANS_QUEUE_ADMIN].tcb_pa = q_pa[2];
    queues[ANS_QUEUE_ADMIN].depth  = ANS_ADMIN_QUEUE_DEPTH;

    queues[ANS_QUEUE_IO].sq     = (ans_nvme_sqe_t *)q_va[3];
    queues[ANS_QUEUE_IO].cq     = (volatile ans_nvme_cqe_t *)q_va[4];
    queues[ANS_QUEUE_IO].tcb    = (ans_nvmmu_tcb_t *)q_va[5];
    queues[ANS_QUEUE_IO].sq_pa  = q_pa[3];
    queues[ANS_QUEUE_IO].cq_pa  = q_pa[4];
    queues[ANS_QUEUE_IO].tcb_pa = q_pa[5];
    queues[ANS_QUEUE_IO].depth  = ANS_IO_QUEUE_DEPTH;

    if (ans_nvme_init(&a->Ctrl, a->Profile, &g_sp_mmio_ops, a, &a->Rtkit,
                      queues) != ANS_NVME_OK) {
        a->FailStage = 23u;
        goto fail;
    }

    g_ans_diag[7] = 0u;
    g_ans_diag[9] = (ULONG)(q_pa[0] & 0xffffffffu);
    g_ans_diag[10] = (ULONG)(q_pa[0] >> 32);
    return SP_RETURN_FOUND;

fail:
    g_ans_diag[7] = a->FailStage ? a->FailStage : 99u;
    sp_unmap_banks(a);
    return SP_RETURN_ERROR;
}

/* ==========================================================================
 * HwInitialize, Passive Initialize & Clean Shutdown Helpers
 * ========================================================================== */

static VOID sp_fence_quiesce_locked(PAPPLE_ANS_ADAPTER a)
{
    a->Ready = FALSE;
    sp_store_release32(&a->AdapterReady, 0);
    a->ShuttingDown = FALSE;
    a->TimerFastArmed = FALSE;
}

static BOOLEAN sp_publish_ready_locked(PAPPLE_ANS_ADAPTER a)
{
    a->Ready = TRUE;
    sp_store_release32(&a->AdapterReady, 1);
    a->LastTimerIntervalUs = APPLE_ANS_MBOX_TIMER_IDLE_US;
    a->RtkitPollAccumUs    = 0u;
    return (a->Ready && !a->ShuttingDown) ? TRUE : FALSE;
}

static BOOLEAN sp_hw_shutdown_hw(PAPPLE_ANS_ADAPTER a, BOOLEAN terminal_shutdown)
{
    BOOLEAN ok = TRUE;

    if (a->Ctrl.enabled && a->BankMapped[ANS_BANK_NVME]) {
        ans_nvme_status_t st;
        if (terminal_shutdown) {
            /* True OS shutdown: assert NVMe CC.SHN=1 (normal shutdown notification).
             * On real Apple ANS2 silicon, CC.SHN=1 is terminal until PMGR reset. */
            st = ans_nvme_shutdown(&a->Ctrl, APPLE_ANS_SHUTDOWN_TIMEOUT_US);
        } else {
            /* Reversible D1-D3 / Stop: issue synchronous NVMe FLUSH when VWC is enabled
             * and no async I/Os remain in flight, then halt cleanly with CC.EN=0. */
            if (a->Ctrl.io_queues_ready && !a->Ctrl.faulted &&
                a->Namespace.valid && a->Namespace.write_cache_enabled &&
                ans_nvme_total_outstanding(&a->Ctrl) == 0ULL) {
                uint32_t flush_tag = 0u;
                if (ans_nvme_alloc_tag(&a->Ctrl, ANS_QUEUE_IO, &flush_tag)) {
                    ans_nvme_sqe_t flush_sqe;
                    ans_nvme_cqe_t flush_cqe;
                    ans_nvme_build_flush_sqe(&flush_sqe, a->Namespace.nsid);
                    if (ans_nvme_exec_sync(&a->Ctrl, ANS_QUEUE_IO, flush_tag, &flush_sqe,
                                           ANS_DMA_NONE, APPLE_ANS_SHUTDOWN_TIMEOUT_US,
                                           &flush_cqe) != ANS_NVME_OK) {
                        ok = FALSE;
                    }
                }
            }
            st = ans_nvme_disable(&a->Ctrl, APPLE_ANS_SHUTDOWN_TIMEOUT_US);
        }
        if (st != ANS_NVME_OK) {
            ok = FALSE;
        }
    }
    if (a->SartReady && a->RtkitReady && !a->Rtkit.crashed &&
        a->Rtkit.state == ANS_RTKIT_STATE_BOOTED && a->BankMapped[ANS_BANK_MBOX]) {
        (void)ans_rtkit_quiesce(&a->Rtkit, APPLE_ANS_SHUTDOWN_TIMEOUT_US);
    }

    if (ok) {
        a->ShutDown = TRUE;
    }
    return ok;
}

static BOOLEAN sp_hw_init_hw(PAPPLE_ANS_ADAPTER a)
{
    g_ans_diag[11]++;
    a->Ready = FALSE;
    sp_store_release32(&a->AdapterReady, 0);
    a->ShuttingDown = FALSE;
    a->ShutDown = FALSE;
    a->TimerFastArmed = FALSE;
    a->ShutdownSrb = NULL;
    a->LastTimerIntervalUs = APPLE_ANS_MBOX_TIMER_IDLE_US;
    a->RtkitPollAccumUs    = 0u;

    if (!a->Profile || !a->BankMapped[ANS_BANK_NVME] || !a->BankMapped[ANS_BANK_MBOX]) {
        g_ans_diag[12] = 1u;
        return FALSE;
    }
    if (a->Rtkit.crashed) {
        g_ans_diag[12] = 12u;
        return FALSE;
    }

    /* Allow clean re-enable after stop, reset, or sleep/hibernate resume */
    a->Ctrl.faulted = false;

    /* Step 1: Bring up, wake from S0ix quiesce, or adopt RTKit IOP firmware */
    uint32_t boot_status = sp_mmio_read32(a, ANS_BANK_NVME, ANS_NVME_BOOT_STATUS);
    g_ans_diag[13] = boot_status;
    BOOLEAN rtkit_online = FALSE;

    if (boot_status == ANS_NVME_BOOT_STATUS_OK &&
        a->RtkitReady && a->Rtkit.state == ANS_RTKIT_STATE_QUIESCED) {
        /* S0ix resume: IOP remained powered in QUIESCED state; wake in-place */
        if (ans_rtkit_wake(&a->Rtkit, APPLE_ANS_SYNC_TIMEOUT_US) == ANS_RTKIT_OK) {
            rtkit_online = TRUE;
        }
    } else if (boot_status == ANS_NVME_BOOT_STATUS_OK) {
        /* Already booted by m1n1 / UEFI: attach post-boot RTKit mailbox responder */
        if (a->RtkitReady && a->Rtkit.state == ANS_RTKIT_STATE_BOOTED) {
            rtkit_online = TRUE;
        } else {
            if (!ans_rtkit_attach_running(&a->Rtkit, &g_sp_mmio_ops, a)) {
                g_ans_diag[12] = 2u;
                return FALSE;
            }
            a->RtkitReady = TRUE;
            rtkit_online = TRUE;
        }
    }

    if (!rtkit_online) {
        if (a->BankMapped[ANS_BANK_ASC] && a->BankMapped[ANS_BANK_SART]) {
            /* Release any prior driver-owned SART entries & pool before cold re-boot */
            if (a->RtkitReady && a->Rtkit.sart != NULL) {
                ans_rtkit_teardown(&a->Rtkit);
            }
            a->RtkitReady = FALSE;
            a->RtkitPoolUsed = 0;

            uint32_t sart_ver = a->SartVersionOverride ? a->SartVersionOverride
                                                       : a->Profile->sart_version;
            if (!ans_sart_init(&a->Sart, &g_sp_mmio_ops, a, sart_ver)) {
                g_ans_diag[12] = 3u;
                return FALSE;
            }
            a->SartReady = TRUE;

            if (!ans_rtkit_init(&a->Rtkit, &g_sp_mmio_ops, a, &a->Sart,
                                &g_sp_rtkit_alloc, a, a->AscDramMask)) {
                g_ans_diag[12] = 4u;
                return FALSE;
            }
            if (ans_rtkit_boot(&a->Rtkit, APPLE_ANS_SYNC_TIMEOUT_US) != ANS_RTKIT_OK) {
                if (!a->Rtkit.crashed) {
                    ans_rtkit_teardown(&a->Rtkit);
                    a->RtkitPoolUsed = 0;
                }
                g_ans_diag[12] = 5u;
                return FALSE;
            }
            a->RtkitReady = TRUE;
        } else {
            g_ans_diag[12] = 6u;
            return FALSE;
        }
    }

    /* Step 2: Enable NVMe controller + linear SQ + NVMMU */
    ans_nvme_status_t en_st = ans_nvme_enable(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US);
    g_ans_diag[14] = (ULONG)en_st;
    if (en_st != ANS_NVME_OK) {
        g_ans_diag[12] = 7u;
        return FALSE;
    }

    /* Step 3: Identify Controller (CNS=1) & Namespace 1 (CNS=0) */
    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;
    RtlZeroMemory(a->IdentifyCtrlVa, ANS_PRP_PAGE_SIZE);
    RtlZeroMemory(a->IdentifyNsVa, ANS_PRP_PAGE_SIZE);

    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_CONTROLLER, 0u, a->IdentifyCtrlPa);
    ans_nvme_status_t id_st = ans_nvme_exec_sync(&a->Ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                                 ANS_DMA_FROM_DEVICE, APPLE_ANS_SYNC_TIMEOUT_US, &cqe);
    if (id_st != ANS_NVME_OK) {
        g_ans_diag[12] = 8u;
        g_ans_diag[15] = (ULONG)id_st;
        (void)ans_nvme_disable(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US);
        return FALSE;
    }

    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_NAMESPACE, 1u, a->IdentifyNsPa);
    id_st = ans_nvme_exec_sync(&a->Ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                               ANS_DMA_FROM_DEVICE, APPLE_ANS_SYNC_TIMEOUT_US, &cqe);
    if (id_st != ANS_NVME_OK) {
        g_ans_diag[12] = 9u;
        g_ans_diag[15] = (ULONG)id_st;
        (void)ans_nvme_disable(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US);
        return FALSE;
    }

    if (!ans_nvme_parse_identify(a->IdentifyCtrlVa, a->IdentifyNsVa, 1u, &a->Namespace)) {
        g_ans_diag[12] = 10u;
        (void)ans_nvme_disable(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US);
        return FALSE;
    }

    /* Configure NSID=1 write-latch protection (M4 Pro/Max Mac16,5 reports NN=3;
     * restrict writes/TRIM/Format strictly to NSID==1 unless explicitly overridden). */
    ans_nvme_configure_nsid_guard(&a->Ctrl,
                                  a->Namespace.controller_nn,
                                  a->AllowMultiNsWrite != FALSE);
    if (a->Namespace.controller_nn > 1u) {
        StorPortDebugPrint(0,
                           "AppleAns: IDENTIFY CONTROLLER reports NN=%u; NSID=1 write guard %s\n",
                           a->Namespace.controller_nn,
                           a->AllowMultiNsWrite ? "OVERRIDDEN (AllowMultiNamespaceWrite=1)"
                                                : "ACTIVE (NSID!=1 writes/DSM/Format blocked)");
    }

    a->MaxTransferBytes = a->Namespace.max_transfer_bytes;
    g_ans_diag[ANS_DIAG_MAX_TRANSFER_BYTES] = a->MaxTransferBytes;

    /* Query live Volatile Write Cache feature state when present, and explicitly
     * enable VWC via SET_FEATURES(FID=0x06, DW11=1) if present but disabled. */
    BOOLEAN vwc_init_en = FALSE;
    BOOLEAN vwc_set_ok  = FALSE;
    if (a->Namespace.write_cache_present) {
        ans_nvme_build_get_features_sqe(&sqe, ANS_NVME_FEAT_VOLATILE_WC);
        if (ans_nvme_exec_sync(&a->Ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                               ANS_DMA_NONE, APPLE_ANS_SYNC_TIMEOUT_US, &cqe) == ANS_NVME_OK) {
            a->Namespace.write_cache_enabled = (cqe.result & 1u) != 0u;
        }
        vwc_init_en = a->Namespace.write_cache_enabled ? TRUE : FALSE;
        if (!a->Namespace.write_cache_enabled) {
            ans_nvme_build_set_features_sqe(&sqe, ANS_NVME_FEAT_VOLATILE_WC, 1u);
            if (ans_nvme_exec_sync(&a->Ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                   ANS_DMA_NONE, APPLE_ANS_SYNC_TIMEOUT_US, &cqe) == ANS_NVME_OK) {
                a->Namespace.write_cache_enabled = true;
                vwc_set_ok = TRUE;
            }
        }
    }
    a->VwcDiagFlags = (a->Namespace.write_cache_enabled ? 1u : 0u) |
                      (a->Namespace.write_cache_present ? 2u : 0u) |
                      (vwc_init_en ? 4u : 0u) |
                      (vwc_set_ok ? 8u : 0u) |
                      ((ULONG)a->Namespace.mdts << 8);
    g_ans_diag[ANS_DIAG_VWC_ENABLED] = a->VwcDiagFlags;

    /* Step 4: Create IO CQ/SQ (+ automatic T8132/T6041 IOQ workaround + multi-queue fallback) */
    id_st = ans_nvme_create_io_queues(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US);
    if (id_st != ANS_NVME_OK) {
        g_ans_diag[12] = 11u;
        g_ans_diag[15] = (ULONG)id_st;
        (void)ans_nvme_disable(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US);
        return FALSE;
    }

    a->ActiveIoQueues = 1u;

    g_ans_diag[12] = 0u;
    g_ans_diag[15] = (ULONG)(a->Namespace.blocks & 0xffffffffu);
    return TRUE;
}

/* One-time StorPort performance optimization setup (must only be called from HwInitialize) */
static VOID sp_init_perf_opts(PAPPLE_ANS_ADAPTER a)
{
    if (a->PerfOptsInitialized) {
        return;
    }
    a->PerfOptsInitialized = TRUE;

    PERF_CONFIGURATION_DATA perf;
    RtlZeroMemory(&perf, sizeof(perf));
    perf.Version = STOR_PERF_VERSION;
    perf.Size    = sizeof(perf);
    if (StorPortInitializePerfOpts(a, TRUE, &perf) == STOR_STATUS_SUCCESS) {
        ULONG supported = perf.Flags;
        /* Single-queue ANS2 keeps StorSynchronizeFullDuplex StartIoLock serialization
         * (NO STOR_PERF_CONCURRENT_CHANNELS), enabling DPC redirection & StartIo completion. */
        RtlZeroMemory(&perf, sizeof(perf));
        perf.Version = STOR_PERF_VERSION;
        perf.Size    = sizeof(perf);
        perf.Flags   = supported & (STOR_PERF_DPC_REDIRECTION |
                                    STOR_PERF_OPTIMIZE_FOR_COMPLETION_DURING_STARTIO |
                                    STOR_PERF_DPC_REDIRECTION_CURRENT_CPU);
        if (perf.Flags != 0u &&
            StorPortInitializePerfOpts(a, FALSE, &perf) == STOR_STATUS_SUCCESS) {
            a->PerfOptsFlags          = perf.Flags;
            a->PerfConcurrentChannels = 0u;
        } else {
            RtlZeroMemory(&perf, sizeof(perf));
            perf.Version = STOR_PERF_VERSION;
            perf.Size    = sizeof(perf);
            perf.Flags   = supported & STOR_PERF_DPC_REDIRECTION;
            if (perf.Flags != 0u &&
                StorPortInitializePerfOpts(a, FALSE, &perf) == STOR_STATUS_SUCCESS) {
                a->PerfOptsFlags          = perf.Flags;
                a->PerfConcurrentChannels = 0u;
            }
        }
    }
}

_Use_decl_annotations_
BOOLEAN AppleAnsPassiveInitialize(PVOID DeviceExtension)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    StorPortInitializeDpc(a, &a->ShutdownDpc, AppleAnsShutdownDpc);
    sp_store_release32(&a->DpcReady, 1);

    /* Publish read-only startup diagnostic telemetry under Services\AppleAns\Parameters\Device */
    sp_write_reg_u32(a, "DiagDriverVer",   APPLE_ANS_DRIVER_VERSION_HEX);
    sp_write_reg_u32(a, "DiagSocChipId",   a->Profile ? a->Profile->chip_id : 0u);
    sp_write_reg_u32(a, "DiagMdtsRaw",     (ULONG)a->Namespace.mdts);
    sp_write_reg_u32(a, "DiagMaxTransfer", a->MaxTransferBytes);
    sp_write_reg_u32(a, "DiagVwcFlags",    a->VwcDiagFlags);
    sp_write_reg_u32(a, "DiagInitIntms",   a->Ctrl.init_intms);
    sp_write_reg_u32(a, "DiagIrqSeenInit", a->IrqSeen ? 1u : 0u);
    sp_write_reg_u32(a, "DiagControllerNn", a->Namespace.controller_nn);
    sp_write_reg_u32(a, "DiagNsid1Guard",
                     (a->Ctrl.nsid1_write_guard && !a->Ctrl.nsid1_write_guard_override &&
                      a->Namespace.controller_nn > 1u) ? 1u : 0u);
    sp_write_reg_u32(a, "DiagReqIoQueues", a->RequestedIoQueues);
    sp_write_reg_u32(a, "DiagActiveIoQueues", a->ActiveIoQueues);
    sp_write_reg_u32(a, "DiagPerfOptsFlags", a->PerfOptsFlags);
    sp_write_reg_u32(a, "DiagPerfChannels",  a->PerfConcurrentChannels);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AppleAnsInitialize(PVOID DeviceExtension)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    if (!sp_hw_init_hw(a)) {
        return FALSE;
    }
    sp_init_perf_opts(a);
    if (sp_publish_ready_locked(a)) {
        StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer,
                             APPLE_ANS_MBOX_TIMER_IDLE_US);
    }
    if (!a->PassiveInitRequested) {
        a->PassiveInitRequested = TRUE;
        (void)StorPortEnablePassiveInitialization(a, AppleAnsPassiveInitialize);
    }
    return TRUE;
}

/* ==========================================================================
 * HwBuildIo - Lock-Free SG -> 4 KiB PRP List & IPA -> PA Translation
 * ========================================================================== */

_Use_decl_annotations_
BOOLEAN AppleAnsBuildIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    PAPPLE_ANS_SRB x = (PAPPLE_ANS_SRB)Srb->SrbExtension;
    if (!x) {
        return TRUE;
    }

    /* Initialize header fields only (avoid zeroing 1 KiB PrpsPa.page[] per I/O) */
    x->Valid          = FALSE;
    x->PrpFailed      = FALSE;
    x->CdbLength      = 0;
    x->TransferLength = 0;
    x->PrpsPa.count   = 0;
    x->PrpsPa.bytes   = 0;

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI ||
        Srb->CdbLength == 0 || Srb->CdbLength > sizeof(x->Cdb)) {
        return TRUE;
    }

    x->CdbLength = Srb->CdbLength;
    x->TransferLength = Srb->DataTransferLength;
    RtlZeroMemory(x->Cdb, sizeof(x->Cdb));
    RtlCopyMemory(x->Cdb, Srb->Cdb, x->CdbLength);

    UCHAR op = x->Cdb[0];
    if ((op == 0x28u || op == 0x88u || op == 0x2au || op == 0x8au) && x->TransferLength > 0) {
        PSTOR_SCATTER_GATHER_LIST sg = StorPortGetScatterGatherList(a, Srb);
        if (!sg || sg->NumberOfElements == 0 || sg->NumberOfElements > ANS_MAX_DATA_PAGES) {
            x->PrpFailed = TRUE;
            return TRUE;
        }

        /* Stream SGL directly into x->PrpsPa (zero 8 KiB spans[] / 4 KiB ipa_prps stack copies) */
        ans_prp_builder_t builder;
        ans_prp_err_t perr = ans_prp_builder_init(&builder, &x->PrpsPa, x->TransferLength, true);
        for (ULONG i = 0; perr == ANS_PRP_OK && i < sg->NumberOfElements; i++) {
            perr = ans_prp_builder_add_span(&builder,
                                            (uint64_t)sg->List[i].PhysicalAddress.QuadPart,
                                            sg->List[i].Length);
        }
        if (perr == ANS_PRP_OK) {
            perr = ans_prp_builder_finish(&builder);
        }
        if (perr != ANS_PRP_OK || !ans_prp_translate(&a->DmaMap, &x->PrpsPa, &x->PrpsPa)) {
            x->PrpFailed = TRUE;
            return TRUE;
        }
    }

    x->Valid = TRUE;
    return TRUE;
}

/* ==========================================================================
 * HwStartIo - PnP, Power, Reset, Flush/Shutdown & Full SCSI -> ANS2 NVMMU
 * ========================================================================== */

static BOOLEAN sp_handle_pnp(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    PSCSI_PNP_REQUEST_BLOCK pnp = (PSCSI_PNP_REQUEST_BLOCK)srb;
    BOOLEAN is_adapter = (pnp->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) != 0;

    if (!is_adapter && (pnp->PathId != 0 || pnp->TargetId != 0 || pnp->Lun != 0)) {
        sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    switch (pnp->PnPAction) {
    case StorStartDevice:
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    case StorQueryCapabilities:
        if (pnp->DataBuffer && pnp->DataTransferLength >= sizeof(STOR_DEVICE_CAPABILITIES)) {
            PSTOR_DEVICE_CAPABILITIES cap = (PSTOR_DEVICE_CAPABILITIES)pnp->DataBuffer;
            cap->Removable         = 0;
            cap->EjectSupported    = 0;
            cap->SurpriseRemovalOK = 0;
            cap->NoDisplayInUI     = 0;
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, pnp->DataTransferLength);
        return TRUE;

    case StorStopDevice:
    case StorRemoveDevice:
    case StorSurpriseRemoval:
        if (is_adapter) {
            STOR_LOCK_HANDLE lock;
            RtlZeroMemory(&lock, sizeof(lock));
            StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
            sp_fence_quiesce_locked(a);
            StorPortReleaseSpinLock(a, &lock);
            StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);

            /* Release InterruptLock around multi-ms FLUSH + CC.EN=0 disable + RTKit quiesce */
            (void)sp_hw_shutdown_hw(a, FALSE);

            RtlZeroMemory(&lock, sizeof(lock));
            StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
            sp_retire_all_slots(a, SRB_STATUS_NO_DEVICE);
            StorPortReleaseSpinLock(a, &lock);
            StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);

            if (pnp->PnPAction == StorRemoveDevice ||
                pnp->PnPAction == StorSurpriseRemoval) {
                /* Tear down RTKit SART entries while SART MMIO is still mapped, then free DMA/MMIO */
                if (a->RtkitReady) {
                    ans_rtkit_teardown(&a->Rtkit);
                    a->RtkitReady = FALSE;
                }
                a->SartReady = FALSE;
                a->RtkitPoolUsed = 0u;
                sp_unmap_banks(a);
            }
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    default:
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;
    }
}

static BOOLEAN sp_handle_power(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    PSCSI_POWER_REQUEST_BLOCK pwr = (PSCSI_POWER_REQUEST_BLOCK)srb;
    BOOLEAN is_adapter = (pwr->SrbPowerFlags & SRB_POWER_FLAGS_ADAPTER_REQUEST) != 0;

    if (!is_adapter) {
        if (pwr->PathId != 0 || pwr->TargetId != 0 || pwr->Lun != 0) {
            sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    if (pwr->DevicePowerState == StorPowerDeviceD0) {
        if (!a->Ready || !a->Ctrl.enabled) {
            STOR_LOCK_HANDLE lock;
            RtlZeroMemory(&lock, sizeof(lock));
            StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
            sp_fence_quiesce_locked(a);
            StorPortReleaseSpinLock(a, &lock);
            StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);

            /* Run multi-ms RTKit wake + NVMe enable + Identify + IOQ setup outside InterruptLock */
            if (!sp_hw_init_hw(a)) {
                sp_complete_srb(a, srb, SRB_STATUS_ERROR, SCSISTAT_GOOD, 0);
                return TRUE;
            }

            RtlZeroMemory(&lock, sizeof(lock));
            StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
            BOOLEAN arm_timer = sp_publish_ready_locked(a);
            StorPortReleaseSpinLock(a, &lock);
            if (arm_timer) {
                StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer,
                                     APPLE_ANS_MBOX_TIMER_IDLE_US);
            }
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    if (pwr->DevicePowerState == StorPowerDeviceD1 ||
        pwr->DevicePowerState == StorPowerDeviceD2 ||
        pwr->DevicePowerState == StorPowerDeviceD3) {
        STOR_LOCK_HANDLE lock;
        RtlZeroMemory(&lock, sizeof(lock));
        StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
        sp_fence_quiesce_locked(a);
        StorPortReleaseSpinLock(a, &lock);
        StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);

        /* Reversible D1-D3: sync FLUSH (if VWC) + CC.EN=0 disable outside InterruptLock */
        BOOLEAN stopped = sp_hw_shutdown_hw(a, FALSE);

        RtlZeroMemory(&lock, sizeof(lock));
        StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
        sp_retire_all_slots(a, SRB_STATUS_NO_DEVICE);
        StorPortReleaseSpinLock(a, &lock);

        sp_complete_srb(a, srb, stopped ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR,
                        SCSISTAT_GOOD, 0);
        return TRUE;
    }

    sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
    return TRUE;
}

static UCHAR sp_min_cdb_len(UCHAR op)
{
    switch (op) {
    case 0x00u: /* TEST UNIT READY */
    case 0x03u: /* REQUEST SENSE */
    case 0x12u: /* INQUIRY */
    case 0x1au: /* MODE SENSE (6) */
    case 0x1bu: /* START STOP UNIT */
    case 0x1eu: /* PREVENT ALLOW MEDIUM REMOVAL */
        return 6u;
    case 0x25u: /* READ CAPACITY (10) */
    case 0x28u: /* READ (10) */
    case 0x2au: /* WRITE (10) */
    case 0x2fu: /* VERIFY (10) */
    case 0x35u: /* SYNCHRONIZE CACHE (10) */
    case 0x42u: /* UNMAP */
    case 0x5au: /* MODE SENSE (10) */
        return 10u;
    case 0xa0u: /* REPORT LUNS */
        return 12u;
    case 0x88u: /* READ (16) */
    case 0x8au: /* WRITE (16) */
    case 0x8fu: /* VERIFY (16) */
    case 0x91u: /* SYNCHRONIZE CACHE (16) */
    case 0x9eu: /* SERVICE ACTION IN (16) */
        return 16u;
    default:
        return 1u;
    }
}

static VOID sp_el2_hvc_ans_reset(VOID)
{
#if defined(_MSC_VER) && defined(_M_ARM64)
    /*
     * Issue EL2 SMCCC64 hypercall WEL2_ANS_RESET_ID (X0 = 0xC6000008, HVC #0).
     * MSVC ARM64 __hvc() loads the variadic argument into X0 and emits `hvc #0`,
     * but reads its scalar return value from X8 (Hyper-V ABI) while m1n1 EL2
     * writes status to X0. Ignore the intrinsic return value and verify actual
     * post-reset readiness directly from ANS2 MMIO (BOOT_STATUS / CSTS).
     */
    (void)__hvc(0u, (ULONGLONG)WEL2_ANS_RESET_ID);
#elif defined(__aarch64__)
    register uint64_t x0 __asm__("x0") = WEL2_ANS_RESET_ID;
    __asm__ volatile("hvc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
#endif
}

static BOOLEAN sp_el2_ans_reset(PAPPLE_ANS_ADAPTER a)
{
    if (!a || !a->BankMapped[ANS_BANK_NVME] || !a->BankMapped[ANS_BANK_MBOX]) {
        return FALSE;
    }

    /*
     * EL2 PMGR+RTKit ANS2 recovery (m1n1 hv_win_ans_reset via WEL2_ANS_RESET_ID)
     * applies only in EL2-managed handoff mode (!a->SartReady). Cold-boot mode
     * owns ASC/SART directly and reboots RTKit inside sp_hw_init_hw().
     */
    if (a->SartReady) {
        return FALSE;
    }

    sp_mmio_barrier(a);
    sp_el2_hvc_ans_reset();
    sp_mmio_barrier(a);
    a->El2ResetCount++;

    uint32_t boot_status = sp_mmio_read32(a, ANS_BANK_NVME, ANS_NVME_BOOT_STATUS);
    uint32_t csts        = sp_mmio_read32(a, ANS_BANK_NVME, ANS_NVME_CSTS);
    g_ans_diag[13] = boot_status;
    if (boot_status != ANS_NVME_BOOT_STATUS_OK ||
        csts == 0xffffffffu ||
        (csts & (ANS_NVME_CSTS_RDY | ANS_NVME_CSTS_CFS)) != 0u) {
        return FALSE;
    }

    /* Clear cached RTKit/NVMe driver state so sp_hw_init_hw() re-attaches cleanly */
    a->RtkitReady                  = FALSE;
    a->Rtkit.crashed               = false;
    a->Rtkit.state                 = ANS_RTKIT_STATE_RESET;
    a->Ctrl.enabled                = false;
    a->Ctrl.io_queues_ready        = false;
    a->Ctrl.ioq_workaround_applied = false;
    a->Ctrl.faulted                = false;
    a->Ctrl.last_csts              = csts;
    return TRUE;
}

static BOOLEAN sp_reset_controller(PAPPLE_ANS_ADAPTER a)
{
    STOR_LOCK_HANDLE lock;
    RtlZeroMemory(&lock, sizeof(lock));
    StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
    sp_fence_quiesce_locked(a);
    a->IrqSeen = FALSE;
    g_ans_diag[ANS_DIAG_IRQ_SEEN] = 0u;
    StorPortReleaseSpinLock(a, &lock);
    StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);

    /* Perform multi-ms CC.EN=0 disable and optional EL2 reset OUTSIDE InterruptLock */
    BOOLEAN need_el2_reset = FALSE;
    if (a->Rtkit.crashed) {
        need_el2_reset = TRUE;
    } else if (a->Ctrl.enabled) {
        /* Normal fast path: standard NVMe CC.EN=0 disable without EL2 intervention */
        if (ans_nvme_disable(&a->Ctrl, APPLE_ANS_SYNC_TIMEOUT_US) != ANS_NVME_OK) {
            need_el2_reset = TRUE;
        }
    }

    BOOLEAN el2_ok = TRUE;
    if (need_el2_reset) {
        el2_ok = sp_el2_ans_reset(a);
    }

    /* Hardware DMA is now halted; retire all pending SRBs under InterruptLock */
    RtlZeroMemory(&lock, sizeof(lock));
    StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
    sp_retire_all_slots(a, SRB_STATUS_BUS_RESET);
    StorPortReleaseSpinLock(a, &lock);

    if (!el2_ok) {
        return FALSE;
    }

    BOOLEAN ok = sp_hw_init_hw(a);
    /*
     * Bounded single-shot EL2 recovery fallback: if CC.EN=0 succeeded (or Ctrl
     * was already disabled) yet re-initialization stalled/faulted on M2 silicon,
     * request one EL2 PMGR+RTKit reset and retry initialization once.
     */
    if (!ok && !need_el2_reset && sp_el2_ans_reset(a)) {
        ok = sp_hw_init_hw(a);
    }

    if (ok) {
        RtlZeroMemory(&lock, sizeof(lock));
        StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
        BOOLEAN arm_timer = sp_publish_ready_locked(a);
        StorPortReleaseSpinLock(a, &lock);
        if (arm_timer) {
            StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer,
                                 APPLE_ANS_MBOX_TIMER_IDLE_US);
        }
    }
    return ok;
}

static BOOLEAN sp_handle_reset(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    if (srb->PathId != 0) {
        sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    BOOLEAN ok = sp_reset_controller(a);
    sp_complete_srb(a, srb, ok ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR, SCSISTAT_GOOD, 0);
    return TRUE;
}

static BOOLEAN sp_handle_ioctl(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb)
{
    if (!srb->DataBuffer || srb->DataTransferLength < sizeof(APPLE_ANS_SRB_IO_CONTROL)) {
        sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    PAPPLE_ANS_SRB_IO_CONTROL hdr = (PAPPLE_ANS_SRB_IO_CONTROL)srb->DataBuffer;
    if (hdr->HeaderLength != sizeof(APPLE_ANS_SRB_IO_CONTROL) ||
        hdr->Signature[0] != 'A' || hdr->Signature[1] != 'N' ||
        hdr->Signature[2] != 'S' || hdr->Signature[3] != '2' ||
        hdr->Signature[4] != 'D' || hdr->Signature[5] != 'I' ||
        hdr->Signature[6] != 'A' || hdr->Signature[7] != 'G' ||
        hdr->ControlCode != APPLE_ANS_IOCTL_GET_DIAG) {
        sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    ULONG payload_avail = srb->DataTransferLength - sizeof(APPLE_ANS_SRB_IO_CONTROL);
    ULONG payload_len = (hdr->Length < payload_avail) ? hdr->Length : payload_avail;
    if (payload_len < (ULONG)sizeof(g_ans_diag)) {
        hdr->ReturnCode = 1u;
        sp_complete_srb(a, srb, SRB_STATUS_DATA_OVERRUN, SCSISTAT_GOOD,
                        sizeof(APPLE_ANS_SRB_IO_CONTROL));
        return TRUE;
    }

    ULONG snap[ANS_DIAG_WORDS];
    STOR_LOCK_HANDLE lock;
    RtlZeroMemory(&lock, sizeof(lock));
    StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);

    ULONG tcb_nz = (a->Ctrl.stats.tcb_stat_nonzero > 0xffffULL)
                       ? 0xffffu
                       : (ULONG)a->Ctrl.stats.tcb_stat_nonzero;
    g_ans_diag[ANS_DIAG_IRQ_COUNT]          = a->IrqCount;
    g_ans_diag[ANS_DIAG_TIMER_DRAIN_COUNT]  = a->TimerDrainCount;
    g_ans_diag[ANS_DIAG_CMD_ERRORS]         = a->CmdErrCount;
    g_ans_diag[ANS_DIAG_MAX_TRANSFER_BYTES] = a->MaxTransferBytes;
    g_ans_diag[ANS_DIAG_IRQ_SEEN]           = a->IrqSeen ? 1u : 0u;
    g_ans_diag[ANS_DIAG_VWC_ENABLED]        = (a->VwcDiagFlags & 0xffffu) | (tcb_nz << 16);
    g_ans_diag[ANS_DIAG_WATCHDOG_DRAINS]    = a->WatchdogDrainCount;
    g_ans_diag[ANS_DIAG_TOTAL_COMPLETIONS]  = (ULONG)(a->Ctrl.stats.completions & 0xffffffffu);

    for (ULONG i = 0u; i < ANS_DIAG_WORDS; i++) {
        snap[i] = g_ans_diag[i];
    }

    StorPortReleaseSpinLock(a, &lock);

    RtlCopyMemory((PUCHAR)srb->DataBuffer + sizeof(APPLE_ANS_SRB_IO_CONTROL),
                  snap, sizeof(snap));
    hdr->ReturnCode = 0u;
    hdr->Length = (ULONG)sizeof(snap);
    sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD,
                    sizeof(APPLE_ANS_SRB_IO_CONTROL) + (ULONG)sizeof(snap));
    return TRUE;
}

static BOOLEAN sp_handle_admin_srb(PAPPLE_ANS_ADAPTER a, PSCSI_REQUEST_BLOCK srb,
                                   PBOOLEAN arm_fast_timer_out)
{
    /* Adapter/device lifecycle SRBs handled before LUN readiness checks */
    switch (srb->Function) {
    case SRB_FUNCTION_PNP:
        return sp_handle_pnp(a, srb);
    case SRB_FUNCTION_POWER:
        return sp_handle_power(a, srb);
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_BUS:
        return sp_handle_reset(a, srb);
    case SRB_FUNCTION_IO_CONTROL:
        return sp_handle_ioctl(a, srb);
    default:
        break;
    }

    if (srb->PathId != 0 || srb->TargetId != 0 || srb->Lun != 0) {
        sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    if (srb->Function == SRB_FUNCTION_FLUSH) {
        if (a->ShutDown) {
            sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (a->ShuttingDown) {
            sp_complete_srb(a, srb, SRB_STATUS_BUSY, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (sp_load_acquire32(&a->AdapterReady) == 0 || a->Ctrl.faulted) {
            sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        return sp_submit_flush_locked(a, &a->IoQueues[0], srb, FALSE, arm_fast_timer_out);
    }

    if (srb->Function == SRB_FUNCTION_SHUTDOWN) {
        if (a->ShutDown) {
            sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (a->ShuttingDown) {
            sp_complete_srb(a, srb, SRB_STATUS_BUSY, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (sp_load_acquire32(&a->AdapterReady) == 0 || a->Ctrl.faulted) {
            sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        /* Fence shutdown until all prior I/Os drain */
        if (ans_nvme_total_outstanding(&a->Ctrl) != 0ULL) {
            (void)StorPortDeviceBusy(a, srb->PathId, srb->TargetId, srb->Lun, 1u);
            sp_complete_srb(a, srb, SRB_STATUS_BUSY, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        return sp_submit_flush_locked(a, &a->IoQueues[0], srb, TRUE, arm_fast_timer_out);
    }

    sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
    return TRUE;
}

static BOOLEAN sp_handle_io_queue_locked(PAPPLE_ANS_ADAPTER a, PAPPLE_ANS_IO_QUEUE q_ctx,
                                         PSCSI_REQUEST_BLOCK srb, PBOOLEAN arm_fast_timer_out)
{
    if (srb->PathId != 0 || srb->TargetId != 0 || srb->Lun != 0) {
        sp_complete_srb(a, srb, SRB_STATUS_NO_DEVICE, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    if (sp_load_acquire32(&a->AdapterReady) == 0 || a->ShuttingDown || a->Ctrl.faulted) {
        sp_complete_srb(a, srb, a->ShuttingDown ? SRB_STATUS_BUSY : SRB_STATUS_NO_DEVICE,
                        SCSISTAT_GOOD, 0);
        return TRUE;
    }

    PAPPLE_ANS_SRB x = (PAPPLE_ANS_SRB)srb->SrbExtension;
    if (srb->Function != SRB_FUNCTION_EXECUTE_SCSI || !x || !x->Valid) {
        sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    UCHAR op = x->Cdb[0];
    if (x->CdbLength < sp_min_cdb_len(op)) {
        sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
        return TRUE;
    }
    PUCHAR buf = (PUCHAR)srb->DataBuffer;
    ULONG buf_len = srb->DataTransferLength;

    switch (op) {
    case 0x00u: /* TEST UNIT READY */
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    case 0x12u: { /* INQUIRY (Standard & EVPD 0x00/0x80/0x83/0xB0/0xB1/0xB2) */
        if ((x->Cdb[1] & 0x02u) != 0u) {
            /* Obsolete CMDDT bit unsupported per SPC-4 */
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        ULONG alloc = (ULONG)ans_get_be16(x->Cdb + 3);
        if (alloc > buf_len) {
            alloc = buf_len;
        }
        if (alloc > 0u && !buf) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        if ((x->Cdb[1] & 1u) != 0u) {
            UCHAR vpd[ANS_SCSI_VPD_MAX_LEN];
            size_t vpd_len = 0;
            if (!ans_scsi_build_inquiry_vpd(&a->Namespace, x->Cdb[2], vpd, sizeof(vpd), &vpd_len)) {
                sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
                return TRUE;
            }
            ULONG copy_len = (alloc < (ULONG)vpd_len) ? alloc : (ULONG)vpd_len;
            if (copy_len > 0u) {
                RtlCopyMemory(buf, vpd, copy_len);
            }
            sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, copy_len);
            return TRUE;
        }

        if (x->Cdb[2] != 0u) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        UCHAR resp[ANS_SCSI_INQUIRY_STD_LEN];
        ans_scsi_build_inquiry_std(&a->Namespace, resp);
        ULONG copy_len = (alloc < sizeof(resp)) ? alloc : (ULONG)sizeof(resp);
        if (copy_len > 0u) {
            RtlCopyMemory(buf, resp, copy_len);
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, copy_len);
        return TRUE;
    }

    case 0x25u: { /* READ CAPACITY (10) */
        if (!buf || buf_len < ANS_SCSI_READ_CAP10_LEN) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        UCHAR resp[ANS_SCSI_READ_CAP10_LEN];
        ans_scsi_build_read_cap10(&a->Namespace, resp);
        RtlCopyMemory(buf, resp, sizeof(resp));
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, (ULONG)sizeof(resp));
        return TRUE;
    }

    case 0x9eu: { /* SERVICE ACTION IN (16): READ CAPACITY (16) */
        if ((x->Cdb[1] & 0x1fu) != 0x10u) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        ULONG alloc = ans_get_be32(x->Cdb + 10);
        ULONG copy_len = (alloc < buf_len) ? alloc : buf_len;
        UCHAR resp[ANS_SCSI_READ_CAP16_LEN];
        if (copy_len > (ULONG)sizeof(resp)) {
            copy_len = (ULONG)sizeof(resp);
        }
        if (copy_len > 0u && !buf) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        ans_scsi_build_read_cap16(&a->Namespace, resp);
        if (copy_len > 0u) {
            RtlCopyMemory(buf, resp, copy_len);
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, copy_len);
        return TRUE;
    }

    case 0xa0u: { /* REPORT LUNS */
        UCHAR resp[ANS_SCSI_REPORT_LUNS_MAX_LEN];
        size_t resp_len = 0;
        if (!ans_scsi_build_report_luns(x->Cdb[2], resp, sizeof(resp), &resp_len)) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        ULONG alloc = ans_get_be32(x->Cdb + 6);
        ULONG copy_len = (alloc < buf_len) ? alloc : buf_len;
        if (copy_len > (ULONG)resp_len) {
            copy_len = (ULONG)resp_len;
        }
        if (copy_len > 0u && !buf) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (copy_len > 0u) {
            RtlCopyMemory(buf, resp, copy_len);
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, copy_len);
        return TRUE;
    }

    case 0x03u: { /* REQUEST SENSE (fixed & descriptor format) */
        ULONG alloc = x->Cdb[4];
        if (alloc > buf_len) {
            alloc = buf_len;
        }
        if (alloc > 0u && !buf) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        UCHAR resp[18];
        RtlZeroMemory(resp, sizeof(resp));
        ULONG resp_len;
        if ((x->Cdb[1] & 1u) != 0u) {
            resp[0] = 0x72u; /* Descriptor format */
            resp[1] = a->SenseKey;
            resp[2] = a->SenseAsc;
            resp[3] = a->SenseAscq;
            resp_len = 8u;
        } else {
            resp[0]  = 0x70u; /* Fixed format */
            resp[2]  = a->SenseKey;
            resp[7]  = 10u;
            resp[12] = a->SenseAsc;
            resp[13] = a->SenseAscq;
            resp_len = 18u;
        }
        a->SenseKey = a->SenseAsc = a->SenseAscq = 0;
        ULONG copy_len = (alloc < resp_len) ? alloc : resp_len;
        if (copy_len > 0u) {
            RtlCopyMemory(buf, resp, copy_len);
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, copy_len);
        return TRUE;
    }

    case 0x1au: case 0x5au: { /* MODE SENSE (6 / 10) */
        BOOLEAN is_ms10 = (op == 0x5au);
        BOOLEAN dbd   = (x->Cdb[1] & 0x08u) != 0u;
        UCHAR pc      = (UCHAR)(x->Cdb[2] >> 6);
        UCHAR page    = (UCHAR)(x->Cdb[2] & 0x3fu);
        UCHAR subpage = x->Cdb[3];
        ULONG alloc   = is_ms10 ? (ULONG)ans_get_be16(x->Cdb + 7) : (ULONG)x->Cdb[4];
        if (alloc > buf_len) {
            alloc = buf_len;
        }
        if (alloc > 0u && !buf) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        UCHAR resp[ANS_SCSI_MODE_SENSE_MAX_LEN];
        size_t resp_len = 0;
        ans_scsi_sense_t sense = { 0, 0, 0 };
        if (!ans_scsi_build_mode_sense(&a->Namespace, is_ms10 ? true : false, dbd ? true : false,
                                       pc, page, subpage, resp, sizeof(resp), &resp_len, &sense)) {
            sp_complete_sense(a, srb, sense.key, sense.asc, sense.ascq);
            return TRUE;
        }
        ULONG copy_len = (alloc < (ULONG)resp_len) ? alloc : (ULONG)resp_len;
        if (copy_len > 0u) {
            RtlCopyMemory(buf, resp, copy_len);
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, copy_len);
        return TRUE;
    }

    case 0x1bu: { /* START STOP UNIT */
        UCHAR start_byte = x->Cdb[4];
        if ((start_byte & 0x02u) != 0u) {
            /* LOEJ=1 unsupported on fixed internal NVMe SSD */
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        UCHAR pwr_cond = (UCHAR)(start_byte >> 4);
        BOOLEAN start  = (start_byte & 0x01u) != 0u;
        if (pwr_cond != 0u || !start) {
            /* Flush volatile write cache before entering standby/stopped state */
            return sp_submit_flush_locked(a, q_ctx, srb, FALSE, arm_fast_timer_out);
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    case 0x1eu: /* PREVENT ALLOW MEDIUM REMOVAL */
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;

    case 0x2fu: case 0x8fu: { /* VERIFY (10 / 16) */
        if (((x->Cdb[1] >> 1) & 0x03u) != 0u) {
            /* BYTCHK != 0 (byte-compare verify) not supported */
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        BOOLEAN is_long = (op == 0x8fu);
        ULONGLONG lba   = is_long ? ans_get_be64(x->Cdb + 2) : (ULONGLONG)ans_get_be32(x->Cdb + 2);
        ULONG blocks    = is_long ? ans_get_be32(x->Cdb + 10) : (ULONG)ans_get_be16(x->Cdb + 7);
        if (blocks > 0u && (lba >= a->Namespace.blocks || (ULONGLONG)blocks > a->Namespace.blocks - lba)) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x21u, 0x00u);
            return TRUE;
        }
        sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
        return TRUE;
    }

    case 0x28u: case 0x2au: case 0x88u: case 0x8au: { /* READ(10/16) / WRITE(10/16) */
        BOOLEAN is_long  = (op == 0x88u || op == 0x8au);
        BOOLEAN is_write = (op == 0x2au || op == 0x8au);
        BOOLEAN fua      = (x->Cdb[1] & 0x08u) != 0u;
        ULONGLONG lba    = is_long ? ans_get_be64(x->Cdb + 2) : (ULONGLONG)ans_get_be32(x->Cdb + 2);
        ULONG blocks     = is_long ? ans_get_be32(x->Cdb + 10) : (ULONG)ans_get_be16(x->Cdb + 7);

        if (blocks == 0u) {
            sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }
        if (lba >= a->Namespace.blocks || (ULONGLONG)blocks > a->Namespace.blocks - lba) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x21u, 0x00u);
            return TRUE;
        }
        if (x->PrpFailed || blocks > 0x10000u ||
            (a->Namespace.max_transfer_bytes != 0u &&
             x->TransferLength > a->Namespace.max_transfer_bytes) ||
            (ULONGLONG)blocks * (ULONGLONG)a->Namespace.block_size != (ULONGLONG)x->TransferLength) {
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        uint32_t tag = 0;
        if (!sp_alloc_free_io_tag(a, q_ctx, &tag)) {
            (void)StorPortDeviceBusy(a, srb->PathId, srb->TargetId, srb->Lun, 1u);
            sp_complete_srb(a, srb, SRB_STATUS_BUSY, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        uint64_t prp1 = 0, prp2 = 0;
        if (!ans_prp_populate_sqe(&x->PrpsPa, q_ctx->PrpListVa[tag], q_ctx->PrpListPa[tag],
                                  &prp1, &prp2)) {
            InterlockedExchange(&q_ctx->Slots[tag].Busy, 0);
            sp_complete_srb(a, srb, SRB_STATUS_INVALID_REQUEST, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        ans_nvme_sqe_t sqe;
        ans_nvme_build_rw_sqe(&sqe, is_write ? true : false, a->Namespace.nsid,
                              lba, (uint16_t)(blocks - 1u), prp1, prp2);
        if (fua) {
            sqe.cdw12 |= ANS_NVME_RW_FUA;
        }

        BOOLEAN was_idle = (!a->IrqSeen && !a->TimerFastArmed)
                               ? (ans_nvme_total_outstanding(&a->Ctrl) == 0ULL)
                               : FALSE;

        q_ctx->Slots[tag].IsWrite       = is_write;
        q_ctx->Slots[tag].IsShutdown    = FALSE;
        q_ctx->Slots[tag].TransferBytes = x->TransferLength;
        MemoryBarrier();
        q_ctx->Slots[tag].Srb           = srb;
        MemoryBarrier();

        uint8_t dma_flags = is_write ? ANS_DMA_TO_DEVICE : ANS_DMA_FROM_DEVICE;
        ans_nvme_status_t sub_st = sp_submit_io_sqe(a, q_ctx, tag, &sqe, dma_flags);
        if (sub_st != ANS_NVME_OK) {
            if (InterlockedCompareExchange(&q_ctx->Slots[tag].Busy, 2, 1) == 1) {
                q_ctx->Slots[tag].Srb           = NULL;
                q_ctx->Slots[tag].IsWrite       = FALSE;
                q_ctx->Slots[tag].IsShutdown    = FALSE;
                q_ctx->Slots[tag].TransferBytes = 0u;
                sp_store_release32(&q_ctx->Slots[tag].Busy, 0);
                if (sub_st == ANS_NVME_PROTECTED) {
                    StorPortDebugPrint(0,
                                       "AppleAns: Blocked write to protected NSID=%u (NN=%u)\n",
                                       sqe.nsid, a->Ctrl.controller_nn);
                    sp_complete_sense(a, srb, ANS_SENSE_DATA_PROTECT, 0x27u, 0x00u);
                } else {
                    sp_complete_srb(a, srb, SRB_STATUS_ERROR, SCSISTAT_GOOD, 0);
                }
            }
        } else if (was_idle && !a->IrqSeen && !a->TimerFastArmed) {
            if (arm_fast_timer_out) {
                *arm_fast_timer_out = TRUE;
            }
        }
        return TRUE;
    }

    case 0x35u: case 0x91u: { /* SYNCHRONIZE CACHE (10 / 16) -> NVMe FLUSH */
        BOOLEAN is_long = (op == 0x91u);
        ULONGLONG lba   = is_long ? ans_get_be64(x->Cdb + 2) : (ULONGLONG)ans_get_be32(x->Cdb + 2);
        ULONG blocks    = is_long ? ans_get_be32(x->Cdb + 10) : (ULONG)ans_get_be16(x->Cdb + 7);
        if (lba >= a->Namespace.blocks || (blocks > 0u && (ULONGLONG)blocks > a->Namespace.blocks - lba)) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x21u, 0x00u);
            return TRUE;
        }
        return sp_submit_flush_locked(a, q_ctx, srb, FALSE, arm_fast_timer_out);
    }

    case 0x42u: { /* UNMAP -> NVMe Dataset Management (opcode 0x09, AD=1) */
        if (!a->Namespace.dsm_supported) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x20u, 0x00u);
            return TRUE;
        }
        if ((x->Cdb[1] & 0x01u) != 0u) {
            /* ANCHOR bit unsupported */
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x24u, 0x00u);
            return TRUE;
        }
        ULONG param_len = (ULONG)ans_get_be16(x->Cdb + 7);
        if (param_len > buf_len) {
            sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x1au, 0x00u);
            return TRUE;
        }
        if (param_len == 0u) {
            sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        uint32_t tag = 0;
        if (!sp_alloc_free_io_tag(a, q_ctx, &tag)) {
            (void)StorPortDeviceBusy(a, srb->PathId, srb->TargetId, srb->Lun, 1u);
            sp_complete_srb(a, srb, SRB_STATUS_BUSY, SCSISTAT_GOOD, 0);
            return TRUE;
        }

        /* Per-tag PrpListVa[tag] is 4 KiB-aligned DMA memory (DSM uses prp2 == 0) */
        uint32_t num_ranges = 0;
        ans_scsi_sense_t sense = { 0, 0, 0 };
        if (!ans_scsi_parse_unmap(&a->Namespace, buf, param_len,
                                  (ans_nvme_dsm_range_t *)q_ctx->PrpListVa[tag],
                                  ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense)) {
            InterlockedExchange(&q_ctx->Slots[tag].Busy, 0);
            sp_complete_sense(a, srb, sense.key, sense.asc, sense.ascq);
            return TRUE;
        }
        if (num_ranges == 0u) {
            InterlockedExchange(&q_ctx->Slots[tag].Busy, 0);
            sp_complete_srb(a, srb, SRB_STATUS_SUCCESS, SCSISTAT_GOOD, param_len);
            return TRUE;
        }

        ans_nvme_sqe_t sqe;
        ans_nvme_build_dsm_sqe(&sqe, a->Namespace.nsid, num_ranges, q_ctx->PrpListPa[tag]);

        BOOLEAN was_idle = (!a->IrqSeen && !a->TimerFastArmed)
                               ? (ans_nvme_total_outstanding(&a->Ctrl) == 0ULL)
                               : FALSE;

        q_ctx->Slots[tag].IsWrite       = TRUE;
        q_ctx->Slots[tag].IsShutdown    = FALSE;
        q_ctx->Slots[tag].TransferBytes = param_len;
        MemoryBarrier();
        q_ctx->Slots[tag].Srb           = srb;
        MemoryBarrier();

        ans_nvme_status_t dsm_st = sp_submit_io_sqe(a, q_ctx, tag, &sqe, ANS_DMA_TO_DEVICE);
        if (dsm_st != ANS_NVME_OK) {
            if (InterlockedCompareExchange(&q_ctx->Slots[tag].Busy, 2, 1) == 1) {
                q_ctx->Slots[tag].Srb           = NULL;
                q_ctx->Slots[tag].IsWrite       = FALSE;
                q_ctx->Slots[tag].IsShutdown    = FALSE;
                q_ctx->Slots[tag].TransferBytes = 0u;
                sp_store_release32(&q_ctx->Slots[tag].Busy, 0);
                if (dsm_st == ANS_NVME_PROTECTED) {
                    StorPortDebugPrint(0,
                                       "AppleAns: Blocked UNMAP/DSM to protected NSID=%u (NN=%u)\n",
                                       sqe.nsid, a->Ctrl.controller_nn);
                    sp_complete_sense(a, srb, ANS_SENSE_DATA_PROTECT, 0x27u, 0x00u);
                } else {
                    sp_complete_srb(a, srb, SRB_STATUS_ERROR, SCSISTAT_GOOD, 0);
                }
            }
        } else if (was_idle && !a->IrqSeen && !a->TimerFastArmed) {
            if (arm_fast_timer_out) {
                *arm_fast_timer_out = TRUE;
            }
        }
        return TRUE;
    }

    default:
        sp_complete_sense(a, srb, ANS_SENSE_ILLEGAL_REQUEST, 0x20u, 0x00u);
        return TRUE;
    }
}

_Use_decl_annotations_
BOOLEAN AppleAnsStartIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    /* StorPort holds StartIoLock across AppleAnsStartIo (StorSynchronizeFullDuplex
     * without STOR_PERF_CONCURRENT_CHANNELS), serializing all submissions and admin
     * SRBs cleanly in StartIoLock -> InterruptLock order with zero ntoskrnl locks. */
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    BOOLEAN arm_fast_timer = FALSE;
    BOOLEAN ret;

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        ret = sp_handle_admin_srb(a, Srb, &arm_fast_timer);
    } else {
        ret = sp_handle_io_queue_locked(a, &a->IoQueues[0], Srb, &arm_fast_timer);
    }

    /* While !IrqSeen, compute & latch TimerFastArmed under InterruptLock, then call
     * RequestTimerCall AFTER releasing InterruptLock (at DISPATCH_LEVEL). */
    if (arm_fast_timer) {
        STOR_LOCK_HANDLE lock;
        RtlZeroMemory(&lock, sizeof(lock));
        StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);
        BOOLEAN do_arm = (a->Ready && !a->ShuttingDown && !a->IrqSeen &&
                          !a->Ctrl.faulted && !a->TimerFastArmed)
                             ? TRUE
                             : FALSE;
        if (do_arm) {
            a->TimerFastArmed = TRUE;
            a->LastTimerIntervalUs = APPLE_ANS_MBOX_TIMER_PREIRQ_US;
        }
        StorPortReleaseSpinLock(a, &lock);

        if (do_arm) {
            StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer,
                                 APPLE_ANS_MBOX_TIMER_PREIRQ_US);
        }
    }
    return ret;
}

/* ==========================================================================
 * HwInterrupt, Adaptive RTKit Mailbox Timer, HwResetBus & HwAdapterControl
 * ========================================================================== */

_Use_decl_annotations_
BOOLEAN AppleAnsInterrupt(PVOID DeviceExtension)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    if (!a->Ready || !a->Ctrl.enabled || a->Ctrl.faulted) {
        return FALSE;
    }

    /* Bounded post-DB re-check loop on single ANS2 I/O CQ (serialized by InterruptLock) */
    PAPPLE_ANS_IO_QUEUE q_ctx = &a->IoQueues[0];
    uint32_t total_drained = 0u;
    BOOLEAN faulted = FALSE;

    for (unsigned pass = 0u; pass < APPLE_ANS_IRQ_MAX_DRAIN_PASSES; pass++) {
        uint32_t drained = 0u;
        ans_nvme_status_t st = ans_nvme_drain_cq(&a->Ctrl, q_ctx->QueueId, ANS_IO_QUEUE_DEPTH,
                                                 sp_on_io_cqe, q_ctx, &drained);
        if (st != ANS_NVME_OK) {
            sp_handle_fatal_fault_locked(a);
            faulted = TRUE;
            break;
        }
        total_drained += drained;
        if (drained == 0u || !ans_nvme_peek_cqe(&a->Ctrl, q_ctx->QueueId)) {
            break;
        }
    }

    if (total_drained > 0u && !a->IrqSeen) {
        a->IrqSeen = TRUE;
        a->TimerFastArmed = FALSE;
        g_ans_diag[ANS_DIAG_IRQ_SEEN] = 1u;
    }

    /* Service RTKit mailbox non-blocking (timeout_us = 0: zero DIRQL stalls) on
     * empty/shared IRQs and periodically every 64th IRQ under sustained I/O. */
    BOOLEAN mbox_activity = FALSE;
    if (!faulted && a->RtkitReady && (total_drained == 0u || (((a->IrqCount + 1u) & 63u) == 0u))) {
        uint64_t rx_before = a->Rtkit.stats.rx_messages;
        if (ans_rtkit_service_noblock(&a->Rtkit, 16u, NULL) == ANS_RTKIT_CRASHED) {
            sp_handle_fatal_fault_locked(a);
            faulted = TRUE;
        }
        mbox_activity = (a->Rtkit.stats.rx_messages != rx_before);
    }

    if (total_drained > 0u || mbox_activity || faulted) {
        a->IrqCount++;
        return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
VOID AppleAnsMboxTimer(PVOID DeviceExtension)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;

    STOR_LOCK_HANDLE lock;
    RtlZeroMemory(&lock, sizeof(lock));
    StorPortAcquireSpinLock(a, InterruptLock, NULL, &lock);

    BOOLEAN active = (a->Ready && !a->Ctrl.faulted) ? TRUE : FALSE;
    BOOLEAN rearm  = FALSE;
    ULONG next_us  = APPLE_ANS_MBOX_TIMER_IDLE_US;

    if (active) {
        if (a->IrqSeen && a->RtkitReady) {
            ULONG step_us = a->LastTimerIntervalUs ? a->LastTimerIntervalUs
                                                   : APPLE_ANS_MBOX_TIMER_IDLE_US;
            if (a->RtkitPollAccumUs < APPLE_ANS_RTKIT_POLL_INTERVAL_US) {
                a->RtkitPollAccumUs += step_us;
            }
        }

        if (a->Ctrl.enabled && ans_nvme_peek_cqe(&a->Ctrl, ANS_QUEUE_IO)) {
            PAPPLE_ANS_IO_QUEUE q_ctx = &a->IoQueues[0];
            uint32_t drained = 0u;
            ans_nvme_status_t cq_st = ans_nvme_drain_cq(&a->Ctrl, q_ctx->QueueId,
                                                        ANS_IO_QUEUE_DEPTH,
                                                        sp_on_io_cqe, q_ctx, &drained);
            if (cq_st != ANS_NVME_OK) {
                sp_handle_fatal_fault_locked(a);
                active = FALSE;
            } else if (drained > 0u) {
                a->TimerDrainCount += drained;
                if (a->IrqSeen) {
                    a->WatchdogDrainCount += drained;
                }
            }
        }

        BOOLEAN io_active = (ans_nvme_total_outstanding(&a->Ctrl) != 0ULL) ? TRUE : FALSE;
        BOOLEAN poll_rtkit = (!a->IrqSeen) ||
                             (a->RtkitPollAccumUs >= APPLE_ANS_RTKIT_POLL_INTERVAL_US);
        if (active && a->RtkitReady && poll_rtkit) {
            a->RtkitPollAccumUs = 0u;
            if (ans_rtkit_service_noblock(&a->Rtkit, 16u, NULL) == ANS_RTKIT_CRASHED) {
                sp_handle_fatal_fault_locked(a);
                active = FALSE;
            }
        }

        if (active && a->Ready && !a->Ctrl.faulted) {
            if (a->IrqSeen) {
                a->TimerFastArmed = FALSE;
                next_us = io_active ? APPLE_ANS_MBOX_TIMER_ACTIVE_US
                                    : APPLE_ANS_MBOX_TIMER_IDLE_US;
            } else {
                a->TimerFastArmed = io_active;
                next_us = io_active ? APPLE_ANS_MBOX_TIMER_PREIRQ_US
                                    : APPLE_ANS_MBOX_TIMER_IDLE_US;
            }
            a->LastTimerIntervalUs = next_us;
            rearm = TRUE;
        }
    }

    StorPortReleaseSpinLock(a, &lock);

    /* Call RequestTimerCall ONLY at DISPATCH_LEVEL (NEVER under InterruptLock at DIRQL):
     * storport.sys uses a single static deferred slot [adapter+0x4b0] at DIRQL and
     * silently drops colliding timer requests, which would permanently kill MboxTimer. */
    if (rearm) {
        StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, next_us);
    }
}

_Use_decl_annotations_
BOOLEAN AppleAnsResetBus(PVOID DeviceExtension, ULONG PathId)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;
    if (PathId != 0) {
        return FALSE;
    }
    return sp_reset_controller(a);
}

_Use_decl_annotations_
SCSI_ADAPTER_CONTROL_STATUS AppleAnsAdapterControl(PVOID DeviceExtension,
                                                   SCSI_ADAPTER_CONTROL_TYPE ControlType,
                                                   PVOID Parameters)
{
    PAPPLE_ANS_ADAPTER a = (PAPPLE_ANS_ADAPTER)DeviceExtension;

    if (ControlType == ScsiQuerySupportedControlTypes) {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (!list) {
            return ScsiAdapterControlUnsuccessful;
        }
        if (list->MaxControlType > ScsiQuerySupportedControlTypes) {
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }
        if (list->MaxControlType > ScsiStopAdapter) {
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (list->MaxControlType > ScsiRestartAdapter) {
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        return ScsiAdapterControlSuccess;
    }

    if (ControlType == ScsiStopAdapter) {
        sp_fence_quiesce_locked(a);
        StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer, 0u);
        BOOLEAN stopped = sp_hw_shutdown_hw(a, FALSE);
        sp_retire_all_slots(a, SRB_STATUS_NO_DEVICE);
        return stopped ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
    }

    if (ControlType == ScsiRestartAdapter) {
        if (!sp_hw_init_hw(a)) {
            return ScsiAdapterControlUnsuccessful;
        }
        if (sp_publish_ready_locked(a)) {
            StorPortNotification(RequestTimerCall, a, AppleAnsMboxTimer,
                                 APPLE_ANS_MBOX_TIMER_IDLE_US);
        }
        return ScsiAdapterControlSuccess;
    }

    return ScsiAdapterControlUnsuccessful;
}

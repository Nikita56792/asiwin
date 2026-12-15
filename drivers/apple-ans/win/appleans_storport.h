/* SPDX-License-Identifier: MIT */
/*
 * appleans_storport.h - Multi-SoC Apple ANS2 Windows 11 ARM64 StorPort miniport.
 *
 * Bridges Windows StorPort (storport.h) to the freestanding portable hardware
 * core (core/ans_soc.h, ans_sart.h, ans_rtkit.h, ans_nvmmu.h).
 */

#ifndef APPLE_ANS_STORPORT_H_
#define APPLE_ANS_STORPORT_H_

#include <ntddk.h>
#include <storport.h>
#include "../core/ans_nvmmu.h"
#include "../core/ans_rtkit.h"
#include "../core/ans_sart.h"
#include "../core/ans_scsi.h"
#include "../core/ans_soc.h"

#define APPLE_ANS_DRIVER_VERSION_HEX    0x0100000Bu /* 1.0.0.11 */
#define APPLE_ANS_SIGNATURE             0x414E5332u /* "ANS2" */
#define APPLE_ANS_MAX_ACCESS_RANGES     5u
#define APPLE_ANS_MBOX_TIMER_PREIRQ_US    1000u     /* 1 ms fast poll while !IrqSeen & IOs active */
#define APPLE_ANS_MBOX_TIMER_ACTIVE_US    25000u    /* 25 ms lock-free RAM peek watchdog while IOs active */
#define APPLE_ANS_MBOX_TIMER_IDLE_US      50000u    /* 50 ms idle watchdog interval */
#define APPLE_ANS_RTKIT_POLL_INTERVAL_US  500000u   /* 500 ms RTKit mailbox service (decoupled from I/O) */
#define APPLE_ANS_IRQ_MAX_DRAIN_PASSES    4u        /* Bounded post-DB CQ re-check passes in ISR */
#define APPLE_ANS_SYNC_TIMEOUT_US       2000000u    /* 2 s init/admin timeout */
#define APPLE_ANS_SHUTDOWN_TIMEOUT_US   500000u     /* 500 ms bounded shutdown/quiesce timeout */
#define WEL2_ANS_RESET_ID               0xC6000008ULL /* EL2 m1n1 PMGR+RTKit ANS2 reset HVC */
#define APPLE_ANS_IOCTL_GET_DIAG        0x00008001u /* Read-only IOCTL_SCSI_MINIPORT diag snapshot */

/* Live diagnostic breadcrumb array indices (g_ans_diag[0..15] backward-compatible; [16..23] perf) */
#define ANS_DIAG_WORDS                  24u
#define ANS_DIAG_IRQ_COUNT              16u
#define ANS_DIAG_TIMER_DRAIN_COUNT      17u
#define ANS_DIAG_CMD_ERRORS             18u
#define ANS_DIAG_MAX_TRANSFER_BYTES     19u
#define ANS_DIAG_IRQ_SEEN               20u
#define ANS_DIAG_VWC_ENABLED            21u /* bit0=final, bit1=pres, bit2=init, bit3=setok, [15:8]=mdts */
#define ANS_DIAG_WATCHDOG_DRAINS        22u
#define ANS_DIAG_TOTAL_COMPLETIONS      23u

/*
 * Uncached common-buffer layout (all sub-buffers 16 KiB or 4 KiB aligned):
 *   - 16 KiB alignment pad
 *   - 6 x 16 KiB queue arrays (Admin SQ/CQ/TCB + IO SQ/CQ/TCB) = 96 KiB
 *   - 64 x 4 KiB per-tag PRP list pages                        = 256 KiB
 *   - 16 x 16 KiB RTKit SART-backed buffer pool                = 256 KiB (16 KiB aligned!)
 *   - 2 x 4 KiB Identify Controller + Namespace pages          = 8 KiB
 */
#define APPLE_ANS_ADMIN_CHUNKS          3u
#define APPLE_ANS_PER_IOQ_CHUNKS        3u
#define APPLE_ANS_QUEUE_CHUNKS          (APPLE_ANS_ADMIN_CHUNKS + APPLE_ANS_PER_IOQ_CHUNKS)
#define APPLE_ANS_IDENTIFY_PAGES        2u
#define APPLE_ANS_RTKIT_POOL_BYTES      (256u * 1024u)
#define APPLE_ANS_COMMON_BYTES_FOR_Q(nioq)                                                        \
    (ANS_QUEUE_ALIGN +                                                                            \
     ((APPLE_ANS_ADMIN_CHUNKS + ((ULONG)(nioq) * APPLE_ANS_PER_IOQ_CHUNKS)) * ANS_QUEUE_ALIGN) +  \
     ((ULONG)(nioq) * ANS_IO_QUEUE_DEPTH * ANS_PRP_PAGE_SIZE) +                                   \
     (APPLE_ANS_IDENTIFY_PAGES * ANS_PRP_PAGE_SIZE) +                                             \
     APPLE_ANS_RTKIT_POOL_BYTES)
#define APPLE_ANS_COMMON_BYTES          APPLE_ANS_COMMON_BYTES_FOR_Q(1u)

struct _APPLE_ANS_ADAPTER;

typedef struct _APPLE_ANS_SLOT {
    volatile LONG        Busy;          /* 0 = free, 1 = active, 2 = retiring */
    ULONG                TransferBytes;
    PSCSI_REQUEST_BLOCK  Srb;
    BOOLEAN              IsWrite;
    BOOLEAN              IsShutdown;
    UCHAR                Pad[ANS_CACHELINE_BYTES - 18u];
} APPLE_ANS_SLOT, *PAPPLE_ANS_SLOT;

ANS_STATIC_ASSERT(sizeof(APPLE_ANS_SLOT) == ANS_CACHELINE_BYTES,
                  ans_slot_must_match_128b_cacheline);

typedef struct _APPLE_ANS_IO_QUEUE {
    struct _APPLE_ANS_ADAPTER *Adapter;
    ULONG                      QueueId; /* ANS_QUEUE_IO (1) */
    PUCHAR                     PrpListVa[ANS_IO_QUEUE_DEPTH];
    ULONGLONG                  PrpListPa[ANS_IO_QUEUE_DEPTH];
    APPLE_ANS_SLOT             Slots[ANS_IO_QUEUE_DEPTH];
} APPLE_ANS_IO_QUEUE, *PAPPLE_ANS_IO_QUEUE;

/* Matches standard WDK SRB_IO_CONTROL (28 bytes) without extra header coupling */
typedef struct _APPLE_ANS_SRB_IO_CONTROL {
    ULONG                HeaderLength;
    UCHAR                Signature[8]; /* "ANS2DIAG" */
    ULONG                Timeout;
    ULONG                ControlCode;
    ULONG                ReturnCode;
    ULONG                Length;
} APPLE_ANS_SRB_IO_CONTROL, *PAPPLE_ANS_SRB_IO_CONTROL;

ANS_STATIC_ASSERT(sizeof(APPLE_ANS_SRB_IO_CONTROL) == 28u, ans_srb_io_control_must_be_28_bytes);

typedef struct _APPLE_ANS_SRB {
    BOOLEAN              Valid;
    BOOLEAN              PrpFailed;
    UCHAR                CdbLength;
    UCHAR                Cdb[16];
    ULONG                TransferLength;
    ans_prp_list_t       PrpsPa;
} APPLE_ANS_SRB, *PAPPLE_ANS_SRB;

typedef struct _APPLE_ANS_ADAPTER {
    ULONG                    Signature;
    ULONG                    FailStage;
    const ans_soc_profile_t *Profile;
    ans_dma_map_t            DmaMap;

    /* Mapped MMIO virtual bases indexed by ans_mmio_bank_t */
    PUCHAR                   Banks[ANS_BANK_COUNT];
    BOOLEAN                  BankMapped[ANS_BANK_COUNT];
    BOOLEAN                  BankOwned[ANS_BANK_COUNT];

    /* ACPI _DSD / registry configuration overrides */
    ULONG                    ChipIdOverride;
    ULONG                    SartVersionOverride;
    ULONGLONG                AscDramMask;
    BOOLEAN                  AllowMultiNsWrite;

    /* Core freestanding hardware engines */
    ans_sart_t               Sart;
    ans_rtkit_t              Rtkit;
    ans_nvme_ctrl_t          Ctrl;
    ans_ns_info_t            Namespace;
    BOOLEAN                  SartReady;
    BOOLEAN                  RtkitReady;
    BOOLEAN                  Ready;
    volatile LONG            AdapterReady;
    BOOLEAN                  ShuttingDown;
    BOOLEAN                  ShutDown;
    BOOLEAN                  PassiveInitRequested;
    BOOLEAN                  PerfOptsInitialized;
    ULONG                    MaxTransferBytes;
    ULONG                    VwcDiagFlags;
    ULONG                    El2ResetCount;

    /* Separate read-mostly/submit fields from ISR/timer-mutated counters (128 B M4 line) */
    UCHAR                    PadIsrCacheline[ANS_CACHELINE_BYTES];
    BOOLEAN                  IrqSeen;
    BOOLEAN                  TimerFastArmed;
    ULONG                    IrqCount;
    ULONG                    TimerDrainCount;
    ULONG                    CmdErrCount;
    ULONG                    WatchdogDrainCount;
    ULONG                    LastTimerIntervalUs;
    ULONG                    RtkitPollAccumUs;

    /* Shutdown DPC (initialized via StorPortEnablePassiveInitialization) */
    STOR_DPC                 ShutdownDpc;
    volatile LONG            DpcReady;
    PSCSI_REQUEST_BLOCK      ShutdownSrb;
    BOOLEAN                  ShutdownFlushOk;

    /* Uncached common buffer & sub-allocations */
    PVOID                    CommonBuffer;
    ULONG                    CommonBufferBytes;
    ULONG                    RequestedIoQueues;
    ULONG                    ActiveIoQueues;
    ULONG                    PerfOptsFlags;
    ULONG                    PerfConcurrentChannels;
    PUCHAR                   IdentifyCtrlVa;
    ULONGLONG                IdentifyCtrlPa;
    PUCHAR                   IdentifyNsVa;
    ULONGLONG                IdentifyNsPa;

    /* Bump allocator inside common buffer for cold-boot RTKit SART buffers */
    PUCHAR                   RtkitPoolVa;
    ULONGLONG                RtkitPoolPa;
    ULONG                    RtkitPoolUsed;

    /* Scalable per-I/O-queue state (1..ANS_MAX_IO_QUEUES) */
    APPLE_ANS_IO_QUEUE       IoQueues[ANS_MAX_IO_QUEUES];

    /* Last SCSI sense data for REQUEST SENSE */
    UCHAR                    SenseKey;
    UCHAR                    SenseAsc;
    UCHAR                    SenseAscq;
} APPLE_ANS_ADAPTER, *PAPPLE_ANS_ADAPTER;

/* StorPort miniport entry points */
sp_DRIVER_INITIALIZE           DriverEntry;
HW_FIND_ADAPTER                AppleAnsFindAdapter;
HW_INITIALIZE                  AppleAnsInitialize;
HW_PASSIVE_INITIALIZE_ROUTINE  AppleAnsPassiveInitialize;
HW_BUILDIO                     AppleAnsBuildIo;
HW_STARTIO                     AppleAnsStartIo;
HW_INTERRUPT                   AppleAnsInterrupt;
HW_RESET_BUS                   AppleAnsResetBus;
HW_ADAPTER_CONTROL             AppleAnsAdapterControl;
HW_TIMER                       AppleAnsMboxTimer;
HW_DPC_ROUTINE                 AppleAnsShutdownDpc;

#endif /* APPLE_ANS_STORPORT_H_ */

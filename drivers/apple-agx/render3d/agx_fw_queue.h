/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Multi-Generation 3D Firmware Command Queue, Stamp/Fence Tracker,
 * gfx-asc Doorbell Transport & TDR (Timeout Detection and Recovery) State Machine
 *
 * Supports:
 *  - TA (Tile/Vertex), 3D (Fragment), Compute (CDM), and FWCtrl channels
 *  - G13 (M1), G14 (M2/Pro/Max), and G16/G16X (M4/M4 Max T6041) firmware schemas
 *  - Monotone 32-bit hardware stamps mapped 1:1 to 64-bit WDDM 3.0 MonitoredFence
 *  - gfx-asc MMIO doorbell submission (including T6041 0x28A600000 ascwrap-v6)
 *  - Context-isolated GPU hang detection & non-BSOD TDR reset state machine
 *
 * Freestanding C11 (no libc/malloc dependencies).
 */

#ifndef APPLE_AGX_RENDER3D_FW_QUEUE_H_
#define APPLE_AGX_RENDER3D_FW_QUEUE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"
#include "agx_uat_packer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Channel indices matching Apple AGX firmware pipe numbering + FWCtrl + Blit/DMA */
typedef enum agx_fw_channel {
    AGX_FW_CHAN_TA      = 0u, /* Tile / Vertex Accelerator */
    AGX_FW_CHAN_3D      = 1u, /* 3D / Fragment Pipeline */
    AGX_FW_CHAN_COMPUTE = 2u, /* Compute / CDM */
    AGX_FW_CHAN_FWCTRL  = 3u, /* Firmware Control Channel */
    AGX_FW_CHAN_BLIT    = 4u, /* Async Copy / Blit DMA Channel */
    AGX_FW_CHAN_COUNT   = 5u
} agx_fw_channel_t;

/* Hardware ring & message geometry (matches Apple AGX / Asahi / J313 contracts) */
#define AGX_FW_WORK_RING_DEFAULT_CAP  0x500u /* 1280 entries x 8 bytes */
#define AGX_FW_CTRL_RING_DEFAULT_CAP  0x100u /* 256 entries x 20 bytes */
#define AGX_FW_RUN_MSG_SIZE           0x30u  /* 48-byte RunCommand payload */
#define AGX_FW_CTRL_MSG_SIZE          0x14u  /* 20-byte FWCtrl message */
#define AGX_FW_MAX_INFLIGHT           256u   /* Deep pipelined submissions (8+ frames) */
#define AGX_FW_STAMP_STRIDE           0x100u /* Apple AGX monotone stamp step */
#define AGX_FW_DEFAULT_TDR_TIMEOUT_MS 2000ULL /* WDDM 3.0 default 2s TDR */
#define AGX_FW_MAX_CONSECUTIVE_TDR    5u     /* WDDM 5-TDRs-in-60s budget */
#define AGX_TVB_BLOCK_SIZE_BYTES      0x10000u /* 64 KiB TVB / Parameter Buffer block */
#define AGX_TBDR_TILE_DIM_PX          32u      /* Apple AGX 32x32 pixel TBDR tile */

/* gfx-asc RTKit mailbox / doorbell MMIO offsets & endpoints */
#define AGX_ASC_CPU_CONTROL_OFF       0x0044u
#define AGX_ASC_CPU_STATUS_OFF        0x0048u
#define AGX_ASC_INBOX_CTRL_OFF        0x8110u
#define AGX_ASC_OUTBOX_CTRL_OFF       0x8114u
#define AGX_ASC_INBOX0_OFF            0x8800u
#define AGX_ASC_INBOX1_OFF            0x8808u
#define AGX_ASC_OUTBOX0_OFF           0x8830u
#define AGX_ASC_OUTBOX1_OFF           0x8838u
/* ascwrap-v6 (G16G/G16S/G16X M4 family) commits RTKit mailbox sends via A2I_SEND1 (0x8808),
 * identical to ascwrap-v4/v5 (0x8840 is the end of the 0x8800..0x8840 mailbox FIFO window). */
#define AGX_ASC_V6_DOORBELL_OFF       AGX_ASC_INBOX1_OFF

#define AGX_ASC_EP_MANAGEMENT         0x00u
#define AGX_ASC_EP_FIRMWARE           0x20u
#define AGX_ASC_EP_DOORBELL           0x21u

#define AGX_ASC_MAILBOX_FULL_BIT      (1u << 16u)
#define AGX_ASC_MAILBOX_EMPTY_BIT     (1u << 17u)

/* Work submission flags */
#define AGX_FW_WORK_FLAG_NONE           0u
#define AGX_FW_WORK_FLAG_NEW_QUEUE      (1u << 0)
#define AGX_FW_WORK_FLAG_INIT_BM        (1u << 1)
#define AGX_FW_WORK_FLAG_HAS_BARRIER    (1u << 2) /* Cross-channel stamp wait */
#define AGX_FW_WORK_FLAG_PREEMPTIBLE    (1u << 3)
#define AGX_FW_WORK_FLAG_JOINED_TA_3D   (1u << 4)
#define AGX_FW_WORK_FLAG_DEFER_DOORBELL (1u << 5) /* Coalesce ASC doorbell until flush */

/* FWCtrl opcodes */
typedef enum agx_fwctrl_op {
    AGX_FWCTRL_OP_NOP            = 0x00u,
    AGX_FWCTRL_OP_INVALIDATE_UAT = 0x01u,
    AGX_FWCTRL_OP_CANCEL_CONTEXT = 0x02u,
    AGX_FWCTRL_OP_RECOVER_ENGINE = 0x03u,
    AGX_FWCTRL_OP_SET_PERF_STATE = 0x04u,
    AGX_FWCTRL_OP_GROW_TVB       = 0x05u
} agx_fwctrl_op_t;

/* Firmware event kinds reported by gfx-asc event ring */
typedef enum agx_fw_event_kind {
    AGX_FW_EVENT_NONE          = 0u,
    AGX_FW_EVENT_FLAG          = 1u, /* Normal completion / stamp signal */
    AGX_FW_EVENT_FAULT         = 2u, /* GPU page/execution fault */
    AGX_FW_EVENT_TIMEOUT       = 3u, /* Firmware watchdog timeout */
    AGX_FW_EVENT_CHANNEL_ERROR = 4u, /* Channel protocol error */
    AGX_FW_EVENT_GROW_TVB      = 5u  /* Tiler Virtual Buffer growth request */
} agx_fw_event_kind_t;

typedef enum agx_fw_status {
    AGX_FW_OK = 0,
    AGX_FW_ERR_INVALID_ARG,
    AGX_FW_ERR_INVALID_CHANNEL,
    AGX_FW_ERR_INVALID_CONTEXT,
    AGX_FW_ERR_VA_OUT_OF_RANGE,
    AGX_FW_ERR_RING_FULL,
    AGX_FW_ERR_INFLIGHT_FULL,
    AGX_FW_ERR_NON_MONOTONE_FENCE,
    AGX_FW_ERR_MMIO_OUT_OF_BOUNDS,
    AGX_FW_ERR_DOORBELL_FAILED,
    AGX_FW_ERR_HUNG_OR_RESETTING,
    AGX_FW_ERR_ADAPTER_REMOVED,
    AGX_FW_ERR_CONTEXT_BANNED,
    AGX_FW_ERR_INVALID_STATE
} agx_fw_status_t;

typedef enum agx_job_state {
    AGX_JOB_EMPTY     = 0u,
    AGX_JOB_SUBMITTED = 1u,
    AGX_JOB_COMPLETED = 2u,
    AGX_JOB_HUNG      = 3u,
    AGX_JOB_ABORTED   = 4u,
    AGX_JOB_RECOVERED = 5u
} agx_job_state_t;

typedef enum agx_tdr_state {
    AGX_TDR_HEALTHY               = 0u,
    AGX_TDR_HANG_DETECTED         = 1u,
    AGX_TDR_QUIESCING             = 2u,
    AGX_TDR_DRAINING              = 3u,
    AGX_TDR_RESETTING_FW          = 4u,
    AGX_TDR_RECOVERED             = 5u,
    AGX_TDR_FATAL_ADAPTER_REMOVED = 6u
} agx_tdr_state_t;

/*
 * Pluggable freestanding MMIO & firmware recovery transport callbacks.
 * `base_phys` passed to read/write is the exact physical MMIO address
 * (e.g., 0x28A608800 on T6041) already validated against profile->gfx_asc.
 */
typedef struct agx_asc_mmio_ops {
    void *ctx;
    bool (*read32)(void *ctx, uint64_t phys_addr, uint32_t *out_val);
    bool (*write32)(void *ctx, uint64_t phys_addr, uint32_t val);
    bool (*write64)(void *ctx, uint64_t phys_addr, uint64_t val);
    void (*memory_barrier)(void *ctx);
    /* Optional platform TDR hooks: quiesce GPU pipes & resume halted FW */
    bool (*quiesce_pipes)(void *ctx, uint32_t context_id, uint32_t channel_mask);
    bool (*resume_firmware)(void *ctx, uint32_t reset_epoch);
} agx_asc_mmio_ops_t;

/* Per-channel work queue ring descriptor */
typedef struct agx_fw_channel_ring {
    agx_fw_channel_t channel;
    uint32_t         capacity;         /* Number of ring slots */
    uint32_t         entry_size_bytes; /* 8 for TA/3D/Compute, 20 for FWCtrl */
    uint64_t         queue_info_gpu_va;
    uint64_t         ring_gpu_va;
    uint64_t        *ring_cpu;         /* Optional caller-supplied 64-bit slot array */
    uint8_t         *ctrl_ring_cpu;    /* Optional caller-supplied FWCtrl byte ring */
    volatile uint32_t *hw_cpu_wptr;    /* Optional mapped queue CPU write ptr */
    volatile uint32_t *hw_gpu_rptr;    /* Optional mapped queue GPU read ptr */
    volatile uint32_t *hw_gpu_done;    /* Optional mapped queue GPU done ptr */
    volatile uint32_t *hw_stamp_ptr;   /* Optional mapped firmware stamp word */
    /* Shadow state (authoritative when hw_* pointers are NULL) */
    uint32_t         cpu_wptr;
    uint32_t         gpu_done_ptr;
    uint32_t         last_allocated_stamp;
    uint32_t         observed_stamp;
    uint32_t         event_slot;
    bool             initialized;
    bool             first_run_pending;
    bool             doorbell_pending;
    uint32_t         pending_doorbell_count;
    uint32_t         active_inflight;
    uint64_t         total_submitted;
    uint64_t         total_completed;
    uint64_t         doorbell_count;
} agx_fw_channel_ring_t;

/* TVB (Tiled Vertex Buffer) / Parameter Buffer auto-scaler (prevents partial renders) */
typedef struct agx_tvb_pool {
    uint32_t block_size_bytes;
    uint32_t min_blocks;
    uint32_t allocated_blocks;
    uint32_t reserved_blocks;
    uint32_t max_blocks;
    uint32_t high_watermark_pct;
    uint32_t peak_blocks_used;
    uint64_t grow_events_handled;
    uint64_t proactive_grows;
    uint64_t partial_renders_avoided;
    uint64_t partial_renders_triggered;
} agx_tvb_pool_t;

/* Multi-queue concurrency & doorbell coalescing telemetry */
typedef struct agx_fw_perf_stats {
    uint32_t max_concurrent_channels;
    uint64_t overlapped_submissions;
    uint64_t coalesced_doorbells_saved;
    uint64_t barrier_submissions;
    uint64_t batch_submissions;
} agx_fw_perf_stats_t;

/* Submission request (maps cleanly from WDDM 3.0 DxgkDdiSubmitCommandVirtual) */
typedef struct agx_fw_work_desc {
    agx_fw_channel_t channel;
    uint32_t         context_id;         /* UAT ASID 1..62 (0 for FWCtrl) */
    uint64_t         work_cmd_gpu_va;    /* 64-byte aligned command buffer VA */
    uint32_t         work_cmd_bytes;
    uint64_t         wddm_monitored_fence; /* Strictly monotone WDDM fence */
    agx_fw_channel_t wait_channel;       /* Valid if AGX_FW_WORK_FLAG_HAS_BARRIER */
    uint32_t         wait_stamp;         /* Hardware stamp to wait on */
    uint32_t         flags;              /* AGX_FW_WORK_FLAG_* */
    uint64_t         submit_tick_ms;     /* Monotonic host timestamp (ms) */
    uint64_t         timeout_ms;         /* 0 => AGX_FW_DEFAULT_TDR_TIMEOUT_MS */
} agx_fw_work_desc_t;

/* Submitted work receipt returned to caller / WDDM scheduler */
typedef struct agx_fw_submit_receipt {
    agx_fw_channel_t channel;
    uint32_t         ring_slot_index;
    uint32_t         new_cpu_wptr;
    uint32_t         hw_stamp;
    uint64_t         wddm_monitored_fence;
    uint64_t         doorbell_mmio_addr;
    uint64_t         doorbell_payload;
    uint8_t          run_msg[AGX_FW_RUN_MSG_SIZE];
} agx_fw_submit_receipt_t;

/* Tracked in-flight submission record */
typedef struct agx_fw_inflight_job {
    agx_job_state_t  state;
    agx_fw_channel_t channel;
    uint32_t         context_id;
    uint32_t         expected_done_ptr;
    uint32_t         hw_stamp;
    uint64_t         wddm_monitored_fence;
    uint64_t         work_cmd_gpu_va;
    uint64_t         submit_tick_ms;
    uint64_t         timeout_ms;
    agx_fw_channel_t wait_channel;
    uint32_t         wait_stamp;
    uint32_t         flags;
} agx_fw_inflight_job_t;

/* Completion notification reported back to WDDM MonitoredFence / VidSch */
typedef struct agx_fw_completion_record {
    agx_fw_channel_t channel;
    uint32_t         context_id;
    uint32_t         hw_stamp;
    uint64_t         wddm_monitored_fence;
    agx_job_state_t  final_state; /* COMPLETED, ABORTED, or RECOVERED */
    bool             faulted;
} agx_fw_completion_record_t;

/* TDR diagnostic & telemetry state */
typedef struct agx_tdr_telemetry {
    agx_tdr_state_t  state;
    uint32_t         tdr_count;
    uint32_t         consecutive_tdr_count;
    uint32_t         reset_epoch;
    uint32_t         last_hung_context_id;
    agx_fw_channel_t last_hung_channel;
    agx_fw_event_kind_t last_fault_event;
    uint64_t         last_hung_fence;
    uint64_t         last_hang_tick_ms;
    uint64_t         last_recovery_tick_ms;
    uint64_t         total_jobs_aborted;
    uint64_t         banned_context_mask; /* Bit N set => UAT context N banned */
} agx_tdr_telemetry_t;

/* Top-level multi-channel AGX firmware queue manager */
typedef struct agx_fw_queue_mgr {
    const agx_hw_profile_t *profile;
    agx_asc_mmio_ops_t      mmio;
    agx_fw_channel_ring_t   channels[AGX_FW_CHAN_COUNT];
    agx_fw_inflight_job_t   inflight[AGX_FW_MAX_INFLIGHT];
    uint32_t                inflight_count;
    uint64_t                retired_ooo[AGX_FW_MAX_INFLIGHT];
    uint32_t                retired_ooo_count;
    uint64_t                last_submitted_wddm_fence;
    uint64_t                completed_wddm_fence;
    uint64_t                default_timeout_ms;
    uint32_t                max_consecutive_tdr;
    agx_tdr_telemetry_t     tdr;
    agx_tvb_pool_t          tvb;
    agx_fw_perf_stats_t     perf;
    bool                    initialized;
} agx_fw_queue_mgr_t;

/* ==========================================================================
 * Helpers: Monotone stamp arithmetic & wire encoders
 * ========================================================================== */

static inline bool agx_fw_stamp_reached(uint32_t observed, uint32_t expected) {
    return (int32_t)(observed - expected) >= 0;
}

bool agx_fw_encode_run_msg(const agx_hw_profile_t *profile,
                           agx_fw_channel_t channel,
                           uint64_t queue_info_gpu_va,
                           uint32_t ring_wptr,
                           uint32_t event_slot,
                           bool new_queue,
                           uint64_t timestamp,
                           uint8_t out_msg[AGX_FW_RUN_MSG_SIZE]);

bool agx_fw_encode_fwctrl_msg(agx_fwctrl_op_t op,
                              uint32_t context_id,
                              uint32_t arg0,
                              uint64_t arg1,
                              uint8_t out_msg[AGX_FW_CTRL_MSG_SIZE]);

/* ==========================================================================
 * Lifecycle & Channel Binding
 * ========================================================================== */

agx_fw_status_t agx_fw_queue_mgr_init(agx_fw_queue_mgr_t *mgr,
                                      const agx_hw_profile_t *profile,
                                      const agx_asc_mmio_ops_t *mmio_ops);

agx_fw_status_t agx_fw_channel_bind(agx_fw_queue_mgr_t *mgr,
                                    agx_fw_channel_t channel,
                                    uint64_t queue_info_gpu_va,
                                    uint64_t ring_gpu_va,
                                    uint64_t *ring_cpu,
                                    uint8_t *ctrl_ring_cpu,
                                    uint32_t capacity,
                                    uint32_t event_slot,
                                    volatile uint32_t *hw_cpu_wptr,
                                    volatile uint32_t *hw_gpu_done,
                                    volatile uint32_t *hw_stamp_ptr);

/* ==========================================================================
 * Submission, gfx-asc Doorbell & Completion Polling
 * ========================================================================== */

agx_fw_status_t agx_fw_submit_work(agx_fw_queue_mgr_t *mgr,
                                   const agx_fw_work_desc_t *desc,
                                   agx_fw_submit_receipt_t *receipt);

/*
 * Batched zero-stall multi-queue submission:
 * Stages `count` work descriptors across TA / 3D / Compute / Blit with deferred
 * doorbells, then flushes ONE memory barrier + ONE coalesced ASC doorbell per
 * dirty channel.
 */
agx_fw_status_t agx_fw_submit_batch(agx_fw_queue_mgr_t *mgr,
                                    const agx_fw_work_desc_t *descs,
                                    uint32_t count,
                                    agx_fw_submit_receipt_t *out_receipts,
                                    uint32_t *out_doorbells_rung);

/* Flush all deferred channel doorbells with a single barrier + coalesced MMIO writes */
agx_fw_status_t agx_fw_flush_doorbells(agx_fw_queue_mgr_t *mgr,
                                       uint32_t *out_doorbells_rung);

/*
 * Proactively reserve/grow TVB (Tiled Vertex Buffer) & Parameter Buffer blocks
 * before TA binning to avoid 30-50% Apple TBDR partial-render flushes.
 */
agx_fw_status_t agx_fw_tvb_reserve_for_scene(agx_fw_queue_mgr_t *mgr,
                                             uint32_t width_px,
                                             uint32_t height_px,
                                             uint32_t estimated_primitives,
                                             uint32_t *out_blocks_allocated);

/* Release reserved TVB blocks after 3D fragment pass completes */
void agx_fw_tvb_release_scene(agx_fw_queue_mgr_t *mgr, uint32_t blocks_used);

/* Issue SET_PERF_STATE over FWCtrl to unlock / ramp GPU P-state */
agx_fw_status_t agx_fw_apply_perf_state(agx_fw_queue_mgr_t *mgr,
                                        uint32_t pstate,
                                        uint32_t target_freq_mhz);

agx_fw_status_t agx_fw_submit_fwctrl(agx_fw_queue_mgr_t *mgr,
                                     agx_fwctrl_op_t op,
                                     uint32_t context_id,
                                     uint32_t arg0,
                                     uint64_t arg1,
                                     uint64_t *out_doorbell_addr);

agx_fw_status_t agx_fw_ring_doorbell(agx_fw_queue_mgr_t *mgr,
                                     agx_fw_channel_t channel,
                                     uint32_t endpoint,
                                     uint64_t payload,
                                     uint64_t *out_mmio_addr);

/*
 * Advance observed hardware completion for a channel (used by interrupt/DPC
 * handler or test harness when shadow registers are in use).
 */
agx_fw_status_t agx_fw_notify_hw_progress(agx_fw_queue_mgr_t *mgr,
                                          agx_fw_channel_t channel,
                                          uint32_t observed_stamp,
                                          uint32_t observed_done_ptr);

/*
 * Poll all channels and retire completed in-flight jobs, advancing
 * `completed_wddm_fence` monotonically for WDDM 3.0 MonitoredFence signaling.
 * Returns number of completion records written to `out_records` (if non-NULL).
 */
uint32_t agx_fw_poll_completions(agx_fw_queue_mgr_t *mgr,
                                 agx_fw_completion_record_t *out_records,
                                 uint32_t max_records);

/* ==========================================================================
 * Hang Detection & TDR (Timeout Detection and Recovery) State Machine
 * ========================================================================== */

/*
 * Inspect in-flight work against `now_ms`. If any job exceeded its timeout,
 * transitions TDR state machine from HEALTHY -> HANG_DETECTED and fills
 * optional diagnostic outputs. Returns true if a hang is detected.
 */
bool agx_fw_check_hang(agx_fw_queue_mgr_t *mgr,
                       uint64_t now_ms,
                       uint32_t *out_hung_context_id,
                       agx_fw_channel_t *out_hung_channel,
                       uint64_t *out_hung_fence);

/*
 * Report an asynchronous firmware fault / timeout / channel-error event
 * received from the gfx-asc event ring.
 */
agx_fw_status_t agx_fw_report_fw_event(agx_fw_queue_mgr_t *mgr,
                                       agx_fw_event_kind_t event_kind,
                                       agx_fw_channel_t channel,
                                       uint32_t context_id,
                                       uint64_t now_ms);

/*
 * Execute the full TDR recovery state machine:
 *   HANG_DETECTED -> QUIESCING -> DRAINING -> RESETTING_FW -> RECOVERED -> HEALTHY
 * (or FATAL_ADAPTER_REMOVED if consecutive TDR budget exceeded).
 *
 * When `reset_all_contexts` is false, only the offending hung context's jobs
 * are aborted/drained and its context is marked banned; healthy contexts remain
 * intact. All aborted jobs emit completion records (faulted=true) so WDDM
 * MonitoredFence waits unblock cleanly without BugCheck 0x116.
 */
agx_fw_status_t agx_fw_tdr_recover(agx_fw_queue_mgr_t *mgr,
                                   uint64_t now_ms,
                                   bool reset_all_contexts,
                                   agx_fw_completion_record_t *out_aborted,
                                   uint32_t max_aborted,
                                   uint32_t *out_aborted_count);

bool agx_fw_context_is_banned(const agx_fw_queue_mgr_t *mgr,
                              uint32_t context_id);

void agx_fw_context_unban(agx_fw_queue_mgr_t *mgr, uint32_t context_id);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_RENDER3D_FW_QUEUE_H_ */

/* SPDX-License-Identifier: MIT */
/*
 * ans_nvmmu.h - Apple ANS2 NVMe controller, NVMMU TCB manager, 4 KiB PRP list
 * builder, linear submission queues, CQ draining, and T8132/T6041 IOQ workaround.
 *
 * Freestanding C11: zero Windows/libc dependencies.
 */

#ifndef APPLE_ANS_NVMMU_H_
#define APPLE_ANS_NVMMU_H_

#include "ans_rtkit.h"
#include "ans_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * NVMe & NVMMU Hardware Register Offsets
 * ========================================================================== */

/* ANS_BANK_NVME registers (unified reg[9] on T8132/T6040/T6041, reg[3] on M1/M2) */
#define ANS_NVME_CAP                  0x0000u
#define ANS_NVME_INTMS                0x000cu
#define ANS_NVME_INTMC                0x0010u
#define ANS_NVME_CC                   0x0014u
#define ANS_NVME_CSTS                 0x001cu
#define ANS_NVME_AQA                  0x0024u
#define ANS_NVME_ASQ                  0x0028u
#define ANS_NVME_ACQ                  0x0030u
#define ANS_NVME_DB_ACQ               0x1004u
#define ANS_NVME_DB_IOCQ              0x100cu
#define ANS_NVME_DB_IOCQ_N(qid)       (0x1004u + ((uint32_t)(qid) * 8u))
#define ANS_NVME_IOQ_CMDS             0x1200u /* T8132/T6041 IOQ workaround */
#define ANS_NVME_IOQ_CQES             0x1208u /* T8132/T6041 IOQ workaround */
#define ANS_NVME_MAX_PEND             0x1210u
#define ANS_NVME_BOOT_STATUS          0x1300u
#define ANS_NVME_BOOT_STATUS_OK       0xde71ce55u

/* Linear SQ & NVMMU registers (inside unified reg[9] on T8132/T6040/T6041 and reg[3] on M1/M2) */
#define ANS_NVME_UNKNOWN_CTRL         0x24008u
#define ANS_NVME_PRP_NULL_CHECK_BIT   (1u << 11)
#define ANS_NVME_LINEAR_SQ_CTRL       0x24908u
#define ANS_NVME_LINEAR_SQ_EN         (1u << 0)
#define ANS_NVME_DB_LINEAR_ASQ        0x2490cu
#define ANS_NVME_DB_LINEAR_IOSQ       0x24910u
#define ANS_NVME_DB_LINEAR_IOSQ_N(qid) (0x24910u + (((uint32_t)(qid) - 1u) * 4u))
#define ANS_NVMMU_NUM                 0x28100u
#define ANS_NVMMU_ASQ_BASE            0x28108u
#define ANS_NVMMU_IOSQ_BASE           0x28110u
#define ANS_NVMMU_TCB_INVAL           0x28118u
#define ANS_NVMMU_TCB_STAT            0x28120u

/* CC / CSTS bits */
#define ANS_NVME_CC_EN                (1u << 0)
#define ANS_NVME_CC_SHN_MASK          (3u << 14)
#define ANS_NVME_CC_SHN_NORMAL        (1u << 14)
#define ANS_NVME_CC_IOSQES_IOCQES     ((7u << 16) | (4u << 20)) /* Apple ANS2: IOSQES=7 (0x00470000), IOCQES=4 */
#define ANS_NVME_CSTS_RDY             (1u << 0)
#define ANS_NVME_CSTS_CFS             (1u << 1)
#define ANS_NVME_CSTS_SHST_MASK       (3u << 2)
#define ANS_NVME_CSTS_SHST_DONE       (2u << 2)

/* NVMe Opcodes */
#define ANS_NVME_ADMIN_DELETE_SQ      0x00u
#define ANS_NVME_ADMIN_CREATE_SQ      0x01u
#define ANS_NVME_ADMIN_DELETE_CQ      0x04u
#define ANS_NVME_ADMIN_CREATE_CQ      0x05u
#define ANS_NVME_ADMIN_IDENTIFY       0x06u
#define ANS_NVME_ADMIN_SET_FEATURES   0x09u
#define ANS_NVME_ADMIN_GET_FEATURES   0x0au
#define ANS_NVME_ADMIN_FORMAT_NVM     0x80u
#define ANS_NVME_ADMIN_SANITIZE       0x84u

#define ANS_NVME_CMD_FLUSH            0x00u
#define ANS_NVME_CMD_WRITE            0x01u
#define ANS_NVME_CMD_READ             0x02u
#define ANS_NVME_CMD_WRITE_UNCORR     0x04u
#define ANS_NVME_CMD_WRITE_ZEROES     0x08u
#define ANS_NVME_CMD_DSM              0x09u

/* Protected primary user namespace ID (M4 Pro/Max Mac16,5 exposes NN=3; NSID 2..3 are
 * hidden system/recovery/firmware namespaces that MUST NOT be written or formatted). */
#define ANS_NVME_USER_NSID            1u

#define ANS_NVME_DSM_AD               (1u << 2) /* Attribute - Deallocate (TRIM) */
#define ANS_NVME_DSM_MAX_RANGES       256u      /* 256 * 16B = 4096B (single PRP1 page) */
#define ANS_NVME_RW_FUA               (1u << 30) /* Force Unit Access (CDW12[30]) */
#define ANS_NVME_FEAT_VOLATILE_WC     0x06u     /* Volatile Write Cache feature ID */
#define ANS_NVME_FEAT_NUM_QUEUES      0x07u     /* Number of Queues feature ID */

#define ANS_NVME_CNS_NAMESPACE        0x00u
#define ANS_NVME_CNS_CONTROLLER       0x01u

/* NVMMU TCB DMA direction flags */
#define ANS_DMA_NONE                  0u
#define ANS_DMA_FROM_DEVICE           1u /* BIT0 */
#define ANS_DMA_TO_DEVICE             2u /* BIT1 */

/* Queue & 4 KiB PRP constants (native 4 KiB page match with Windows) */
#define ANS_QUEUE_ADMIN               0u
#define ANS_QUEUE_IO                  1u
#define ANS_MAX_IO_QUEUES             1u /* Apple ANS2 hardware has 1 Linear I/O queue + 1 NVMMU IOSQ base */
#define ANS_TOTAL_QUEUES              (1u + ANS_MAX_IO_QUEUES) /* 0=Admin, 1=I/O */
#define ANS_QUEUE_ALIGN               16384u
#define ANS_CACHELINE_BYTES           128u /* Apple Silicon (M1-M4) cache-line size */
#define ANS_ADMIN_QUEUE_DEPTH         64u
#define ANS_IO_QUEUE_DEPTH            64u
#define ANS_MAX_INFLIGHT_TAGS         (ANS_IO_QUEUE_DEPTH - 1u) /* 63: matches MAX_PEND=(63<<16)|63 */
#define ANS_PRP_PAGE_SIZE             4096u
#define ANS_PRP_PAGE_MASK             (ANS_PRP_PAGE_SIZE - 1u)
#define ANS_DEFAULT_TRANSFER          (512u * 1024u)
#define ANS_MAX_TRANSFER              (512u * 1024u) /* 512 KiB (128 breaks, proven 1.0.0.11) */
#define ANS_MAX_DATA_PAGES            ((ANS_MAX_TRANSFER / ANS_PRP_PAGE_SIZE) + 1u) /* 129 */

/* ==========================================================================
 * Hardware Wire Structures (Compile-Time Size Verified)
 * ========================================================================== */

typedef struct ans_nvme_sqe {
    uint8_t  opcode;
    uint8_t  flags;
    uint8_t  tag;   /* Apple ANS2 linear SQ slot id [0..63] */
    uint8_t  rsvd;
    uint32_t nsid;
    uint32_t cdw2;
    uint32_t cdw3;
    uint64_t metadata;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} ans_nvme_sqe_t;

typedef struct ans_nvme_cqe {
    uint32_t result;
    uint32_t result_hi;
    uint32_t sq_head_id;
    uint32_t tail;  /* [15:0] tag, [16] phase, [31:17] status */
} ans_nvme_cqe_t;

typedef struct ans_nvmmu_tcb {
    uint8_t  opcode;
    uint8_t  dma_flags;
    uint8_t  slot_id;
    uint8_t  unk0;
    uint32_t length; /* NVMe CDW12[15:0] zero-based NLB */
    uint64_t unk1[2];
    uint64_t prp1;
    uint64_t prp2;
    uint64_t unk2[2];
    uint64_t aes_iv;
    uint64_t aes_unk[8];
} ans_nvmmu_tcb_t;

typedef struct ans_nvme_dsm_range {
    uint32_t cattr; /* Context Attributes */
    uint32_t nlb;   /* Length in logical blocks (1-based) */
    uint64_t slba;  /* Starting LBA */
} ans_nvme_dsm_range_t;

#if defined(_MSC_VER) && !defined(__clang__)
#define ANS_STATIC_ASSERT(cond, name) typedef char ans_static_assert_##name[(cond) ? 1 : -1]
#else
#define ANS_STATIC_ASSERT(cond, name) _Static_assert((cond), #name)
#endif

ANS_STATIC_ASSERT(sizeof(ans_nvme_sqe_t)       == 64u,  ans_nvme_sqe_t_must_be_64_bytes);
ANS_STATIC_ASSERT(sizeof(ans_nvme_cqe_t)       == 16u,  ans_nvme_cqe_t_must_be_16_bytes);
ANS_STATIC_ASSERT(sizeof(ans_nvmmu_tcb_t)      == 128u, ans_nvmmu_tcb_t_must_be_128_bytes);
ANS_STATIC_ASSERT(sizeof(ans_nvme_dsm_range_t) == 16u,  ans_nvme_dsm_range_t_must_be_16_bytes);
ANS_STATIC_ASSERT((ANS_MAX_DATA_PAGES - 1u) * sizeof(uint64_t) <= ANS_PRP_PAGE_SIZE,
                  ans_prp_list_must_fit_single_4k_page);

static inline uint16_t ans_cqe_tag(const ans_nvme_cqe_t *cqe)
{
    return (uint16_t)(cqe->tail & 0xffffu);
}

static inline uint32_t ans_cqe_phase(const ans_nvme_cqe_t *cqe)
{
    return (cqe->tail >> 16) & 1u;
}

static inline uint16_t ans_cqe_status(const ans_nvme_cqe_t *cqe)
{
    return (uint16_t)(cqe->tail >> 17);
}

/* ==========================================================================
 * 4 KiB PRP List Builder Types
 * ========================================================================== */

typedef enum ans_prp_err {
    ANS_PRP_OK       = 0,
    ANS_PRP_INVALID  = 1,
    ANS_PRP_RANGE    = 2,
    ANS_PRP_LENGTH   = 3,
    ANS_PRP_FRAGMENT = 4
} ans_prp_err_t;

typedef struct ans_sg_span {
    uint64_t address;
    uint32_t length;
} ans_sg_span_t;

typedef struct ans_prp_list {
    uint64_t page[ANS_MAX_DATA_PAGES]; /* page[0] retains initial byte offset */
    uint32_t count;
    uint32_t bytes;
} ans_prp_list_t;

typedef struct ans_prp_builder {
    ans_prp_list_t *out;
    uint32_t        transfer_bytes;
    uint32_t        total;
    uint32_t        left;
    uint64_t        expected;
    bool            allow_repeated_pages;
} ans_prp_builder_t;

ans_prp_err_t ans_prp_builder_init(ans_prp_builder_t *b, ans_prp_list_t *out,
                                   uint32_t transfer_bytes, bool allow_repeated_pages);
ans_prp_err_t ans_prp_builder_add_span(ans_prp_builder_t *b, uint64_t address, uint32_t length);
ans_prp_err_t ans_prp_builder_finish(ans_prp_builder_t *b);

ans_prp_err_t ans_sg_to_prps(const ans_sg_span_t *sg, size_t sg_count,
                             uint32_t transfer_bytes, bool allow_repeated_pages,
                             ans_prp_list_t *out);

bool ans_prp_translate(const ans_dma_map_t *dma_map,
                       const ans_prp_list_t *in_ipa,
                       ans_prp_list_t *out_pa);

/*
 * Materialize translated PA PRP pages into (prp1, prp2).
 * When pa_prps->count > 2, writes page[1..count-1] into the 4 KiB-aligned
 * prp_list_va page and returns prp_list_pa in *prp2_out.
 */
bool ans_prp_populate_sqe(const ans_prp_list_t *pa_prps,
                          uint8_t *prp_list_va, uint64_t prp_list_pa,
                          uint64_t *prp1_out, uint64_t *prp2_out);

/* ==========================================================================
 * Controller & Queue State
 * ========================================================================== */

typedef enum ans_nvme_status {
    ANS_NVME_OK        = 0,
    ANS_NVME_EMPTY     = 1,
    ANS_NVME_INVALID   = -1,
    ANS_NVME_BUSY      = -2,
    ANS_NVME_TIMEOUT   = -3,
    ANS_NVME_STATE     = -4,
    ANS_NVME_FAULT     = -5,
    ANS_NVME_CRASHED   = -6,
    ANS_NVME_CMD_ERR   = -7,
    ANS_NVME_PROTECTED = -8
} ans_nvme_status_t;

typedef struct ans_nvme_queue {
    /* Read-only after queue initialization */
    ans_nvme_sqe_t          *sq;
    volatile ans_nvme_cqe_t *cq;
    ans_nvmmu_tcb_t         *tcb;
    uint64_t                 sq_pa;
    uint64_t                 cq_pa;
    uint64_t                 tcb_pa;
    uint32_t                 depth;
    uint8_t                  pad_ro[ANS_CACHELINE_BYTES];

    /* Completion-side hot state (mutated exclusively under InterruptLock) */
    uint32_t                 cq_head;
    uint32_t                 cq_phase;
    uint8_t                  pad_cq[ANS_CACHELINE_BYTES];

    /* Shared submit/complete tag mask */
    uint64_t                 outstanding_mask;
} ans_nvme_queue_t;

typedef struct ans_ns_info {
    uint64_t blocks;
    uint32_t block_size;
    uint32_t nsid;
    uint32_t controller_nn; /* IDENTIFY CONTROLLER NN (bytes 516..519; live Mac16,5 = 3) */
    uint32_t max_transfer_bytes;
    uint8_t  mdts;
    bool     write_cache_present;
    bool     write_cache_enabled;
    bool     dsm_supported;
    bool     has_nguid;
    bool     has_eui64;
    bool     valid;
    uint8_t  nguid[16];
    uint8_t  eui64[8];
    char     model[41];
    char     serial[21];
    char     firmware[9];
} ans_ns_info_t;

typedef struct ans_nvme_stats {
    uint8_t  pad_pre[ANS_CACHELINE_BYTES];
    /* Submit-path hot counters (separate 128 B M4 cache line from completion counters) */
    uint64_t submissions;
    uint64_t write_guard_blocks; /* Rejected destructive ops targeting NSID != 1 when NN > 1 */
    uint8_t  pad_submit[ANS_CACHELINE_BYTES];
    /* Completion-path hot counters (separate 128 B M4 cache line from submit counters) */
    uint64_t completions;
    uint64_t invalid_cqes;
    uint64_t tcb_stat_nonzero;
    uint8_t  pad_complete[ANS_CACHELINE_BYTES];
} ans_nvme_stats_t;

ANS_STATIC_ASSERT(offsetof(ans_nvme_stats_t, completions) -
                  offsetof(ans_nvme_stats_t, submissions) >= ANS_CACHELINE_BYTES,
                  ans_stats_submit_complete_must_be_128b_separated);

typedef struct ans_nvme_ctrl {
    const ans_soc_profile_t *profile;
    const ans_mmio_ops_t    *ops;
    void                    *ctx;
    ans_rtkit_t             *rtkit; /* Optional; serviced during waits */
    ans_nvme_queue_t         q[ANS_TOTAL_QUEUES]; /* 0 = Admin, 1..ANS_MAX_IO_QUEUES = I/O */
    ans_nvme_stats_t         stats;
    uint32_t                 requested_io_queues;
    uint32_t                 active_io_queues;
    uint32_t                 mqes_depth;
    uint32_t                 num_queues_hw;
    uint32_t                 cap_timeout_ms;
    uint32_t                 last_csts;
    uint32_t                 init_intms;
    uint32_t                 controller_nn;
    bool                     nsid1_write_guard;
    bool                     nsid1_write_guard_override;
    bool                     enabled;
    bool                     io_queues_ready;
    bool                     ioq_workaround_applied;
    bool                     faulted;
} ans_nvme_ctrl_t;

/* Callback invoked for each CQE drained by ans_nvme_drain_cq */
typedef void (*ans_cqe_cb_t)(void *cb_ctx, const ans_nvme_cqe_t *cqe);

/* Controller initialization & lifecycle */
ans_nvme_status_t ans_nvme_init(ans_nvme_ctrl_t *ctrl,
                                const ans_soc_profile_t *profile,
                                const ans_mmio_ops_t *ops, void *ctx,
                                ans_rtkit_t *rtkit,
                                const ans_nvme_queue_t queues[2]);

ans_nvme_status_t ans_nvme_init_mq(ans_nvme_ctrl_t *ctrl,
                                   const ans_soc_profile_t *profile,
                                   const ans_mmio_ops_t *ops, void *ctx,
                                   ans_rtkit_t *rtkit,
                                   const ans_nvme_queue_t *queues,
                                   uint32_t queue_count);

uint32_t ans_nvme_active_io_queues(const ans_nvme_ctrl_t *ctrl);
uint64_t ans_nvme_total_outstanding(const ans_nvme_ctrl_t *ctrl);

ans_nvme_status_t ans_nvme_enable(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us);
ans_nvme_status_t ans_nvme_create_io_queues(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us);
ans_nvme_status_t ans_nvme_disable(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us);
ans_nvme_status_t ans_nvme_shutdown(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us);

/* Configure NSID=1 namespace-bound write-latch protection (OpenBoot Issue #1 guard).
 * When controller_nn > 1 and !allow_override, destructive commands (WRITE, WRITE_ZEROES,
 * WRITE_UNCORR, DSM, FORMAT_NVM, SANITIZE) targeting NSID != 1 fail closed with
 * ANS_NVME_PROTECTED before touching SQ/TCB/doorbell. */
void ans_nvme_configure_nsid_guard(ans_nvme_ctrl_t *ctrl,
                                   uint32_t controller_nn,
                                   bool allow_override);

bool ans_nvme_cmd_allowed(const ans_nvme_ctrl_t *ctrl,
                          uint32_t queue_id,
                          uint8_t opcode,
                          uint32_t nsid);

/* Tag allocation, submission, polling & CQ draining */
bool ans_nvme_alloc_tag(const ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t *tag_out);

ans_nvme_status_t ans_nvme_prepare_sqe(ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t tag,
                                       const ans_nvme_sqe_t *sqe, uint8_t dma_flags);

ans_nvme_status_t ans_nvme_ring_sq_db(ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t tag);

ans_nvme_status_t ans_nvme_submit(ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t tag,
                                  const ans_nvme_sqe_t *sqe, uint8_t dma_flags);

bool ans_nvme_peek_cqe(const ans_nvme_ctrl_t *ctrl, uint32_t queue_id);

ans_nvme_status_t ans_nvme_poll_cqe(ans_nvme_ctrl_t *ctrl, uint32_t queue_id,
                                    ans_nvme_cqe_t *cqe_out);

ans_nvme_status_t ans_nvme_drain_cq(ans_nvme_ctrl_t *ctrl, uint32_t queue_id,
                                    uint32_t max_count, ans_cqe_cb_t cb, void *cb_ctx,
                                    uint32_t *drained_out);

ans_nvme_status_t ans_nvme_exec_sync(ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t tag,
                                     const ans_nvme_sqe_t *sqe, uint8_t dma_flags,
                                     uint32_t timeout_us, ans_nvme_cqe_t *cqe_out);

/* SQE builders & Identify parser */
void ans_nvme_build_identify_sqe(ans_nvme_sqe_t *sqe, uint32_t cns, uint32_t nsid,
                                 uint64_t prp1_pa);

void ans_nvme_build_rw_sqe(ans_nvme_sqe_t *sqe, bool is_write, uint32_t nsid,
                           uint64_t lba, uint16_t nlb_zero_based,
                           uint64_t prp1_pa, uint64_t prp2_pa);

void ans_nvme_build_flush_sqe(ans_nvme_sqe_t *sqe, uint32_t nsid);

void ans_nvme_build_get_features_sqe(ans_nvme_sqe_t *sqe, uint32_t fid);

void ans_nvme_build_set_features_sqe(ans_nvme_sqe_t *sqe, uint32_t fid, uint32_t cdw11);

void ans_nvme_build_dsm_sqe(ans_nvme_sqe_t *sqe, uint32_t nsid,
                            uint32_t num_ranges, uint64_t prp1_pa);

bool ans_nvme_parse_identify(const uint8_t ctrl_buf[4096],
                             const uint8_t ns_buf[4096],
                             uint32_t nsid,
                             ans_ns_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANS_NVMMU_H_ */

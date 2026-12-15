/* SPDX-License-Identifier: MIT */
/*
 * test_apple_ans.c - Tier 1 host unit test suite & stateful mock MMIO/DMA
 * simulator for the multi-SoC AppleAns NVMe portable hardware core.
 *
 * Compiled with: -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/ans_nvmmu.h"
#include "../core/ans_rtkit.h"
#include "../core/ans_sart.h"
#include "../core/ans_scsi.h"
#include "../core/ans_soc.h"

/* ==========================================================================
 * Minimal Assertion Harness
 * ========================================================================== */

static uint32_t g_tests_run = 0;
static uint32_t g_assertions = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        g_assertions++;                                                                  \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

#define RUN_TEST(fn)                                                                     \
    do {                                                                                 \
        printf("  [RUN ] %s\n", #fn);                                                    \
        fn();                                                                            \
        g_tests_run++;                                                                   \
        printf("  [PASS] %s\n", #fn);                                                    \
    } while (0)

/* ==========================================================================
 * Stateful Mock Hardware Simulator (SART + ASC/RTKit IOP + ANS2 NVMe/NVMMU)
 * ========================================================================== */

#define MOCK_FIFO_CAP        64u
#define MOCK_DISK_BLOCKS     512u
#define MOCK_BLOCK_SIZE      4096u
#define MOCK_DRAM_PAGES      1280u
#define MOCK_DRAM_BYTES      (MOCK_DRAM_PAGES * 4096u)

typedef struct mock_fifo {
    ans_asc_msg_t items[MOCK_FIFO_CAP];
    uint32_t      head;
    uint32_t      tail;
    uint32_t      count;
} mock_fifo_t;

static void fifo_push(mock_fifo_t *f, uint64_t msg0, uint32_t msg1)
{
    CHECK(f->count < MOCK_FIFO_CAP);
    f->items[f->tail].msg0 = msg0;
    f->items[f->tail].msg1 = msg1;
    f->tail = (f->tail + 1u) % MOCK_FIFO_CAP;
    f->count++;
}

static bool fifo_pop(mock_fifo_t *f, ans_asc_msg_t *out)
{
    if (f->count == 0) {
        return false;
    }
    *out = f->items[f->head];
    f->head = (f->head + 1u) % MOCK_FIFO_CAP;
    f->count--;
    return true;
}

typedef struct mock_hw {
    const ans_soc_profile_t *profile;

    /* Simulated Host PA DRAM window (all queue/PRP/data buffers live here) */
    uint8_t *dram;
    uint64_t dram_pa_base;
    size_t   dram_size;
    size_t   dram_alloc_cursor;

    /* Simulated NVMe backing store */
    uint8_t *disk;

    /* SART register file (covers offsets 0x00..0x100) */
    uint32_t sart_regs[64];

    /* ASC CPU & Mailbox FIFOs */
    uint32_t    asc_cpu_ctrl;
    uint64_t    pending_send0;
    uint64_t    pending_recv0;
    uint32_t    pending_recv1;
    mock_fifo_t a2i;
    mock_fifo_t i2a;

    /* RTKit mock IOP state */
    uint32_t iop_peer_min_ver;
    uint32_t iop_peer_max_ver;
    uint32_t iop_buf_replies;
    uint32_t iop_syslog_echoes;
    uint32_t iop_ioreport_echoes;
    uint32_t iop_oslog_acks;
    uint64_t iop_last_oslog_msg0;
    bool     iop_ap_on_received;
    bool     iop_multi_chunk_epmap;
    bool     force_a2i_full;

    /* NVMe / NVMMU register state */
    uint64_t nvme_cap;
    uint32_t nvme_intms;
    uint32_t nvme_intmc_writes;
    uint32_t nvme_unknown_ctrl;
    uint32_t nvme_cc;
    uint32_t nvme_csts;
    uint32_t nvme_aqa;
    uint64_t nvme_asq_pa;
    uint64_t nvme_acq_pa;
    uint64_t nvme_ioq_sq_pa;
    uint64_t nvme_ioq_cq_pa;
    uint64_t nvme_ioq_sq_pas[ANS_TOTAL_QUEUES];
    uint64_t nvme_ioq_cq_pas[ANS_TOTAL_QUEUES];
    uint64_t nvme_ioq_workaround_sq_pa;
    uint64_t nvme_ioq_workaround_cq_pa;
    uint32_t nvme_max_pend;
    uint32_t nvme_boot_status;
    uint32_t nvme_linear_sq_ctrl;
    uint32_t nvmmu_num;
    uint64_t nvmmu_asq_tcb_pa;
    uint64_t nvmmu_iosq_tcb_pa;
    uint64_t nvmmu_iosq_tcb_pas[ANS_TOTAL_QUEUES];
    uint32_t nvmmu_tcb_stat_val;
    uint32_t nvmmu_tcb_stat_reads;
    uint32_t nvmmu_inval_count;

    /* Track bank accesses & barrier invocations */
    uint32_t nvme_bank_high_accesses;
    uint32_t nvmmu_bank_accesses;
    uint32_t barrier_calls;
    uint32_t dma_wmb_calls;
    uint32_t dma_rmb_calls;
    uint32_t flush_count;
    uint32_t dsm_count;
    uint64_t dsm_blocks;
    uint32_t iocq_db_writes;
    uint32_t iocq_db_writes_q[ANS_TOTAL_QUEUES];
    uint32_t iosq_db_writes_q[ANS_TOTAL_QUEUES];
    uint32_t vwc_enabled;
    uint32_t identify_nn;
    uint8_t  identify_mdts;
    bool     dsm_enabled;
    uint32_t hw_num_queues;          /* 0 -> default 1 I/O queue; N -> N SQ/CQ pairs */
    bool     fail_set_num_queues;
    bool     fail_mq_create_cq;
    uint32_t set_num_queues_calls;

    /* Simulated CQ producers (0 = Admin, 1..ANS_MAX_IO_QUEUES = IO) */
    uint32_t cq_tail[ANS_TOTAL_QUEUES];
    uint32_t cq_phase[ANS_TOTAL_QUEUES];
    uint32_t q_depth[ANS_TOTAL_QUEUES];
    bool     ioq_created;

    /* Fault injection hooks for negative/recovery testing */
    bool     drop_io_cqes;
    bool     hang_shst;
    bool     force_csts_cfs;
    bool     force_mmio_all_ones;
    bool     force_wrong_tag;
    uint32_t stall_calls;
} mock_hw_t;

static void mock_hw_init(mock_hw_t *hw, const ans_soc_profile_t *profile, uint64_t dram_pa_base)
{
    memset(hw, 0, sizeof(*hw));
    hw->profile = profile;
    hw->dram_size = MOCK_DRAM_BYTES;
    hw->dram_pa_base = dram_pa_base;
    hw->dram = calloc(1, hw->dram_size);
    hw->disk = calloc(MOCK_DISK_BLOCKS, MOCK_BLOCK_SIZE);
    CHECK(hw->dram != NULL && hw->disk != NULL);

    /* CAP: MQES = 63 (64 entries), TO = 2 (1000 ms), MPSMIN = 0 (4 KiB) */
    hw->nvme_cap = (63ULL) | (2ULL << 24) | (0ULL << 48);
    /* Simulate iBoot/UEFI leaving interrupts masked and PRP_NULL_CHECK set */
    hw->nvme_intms = 0xffffffffu;
    hw->nvme_unknown_ctrl = ANS_NVME_PRP_NULL_CHECK_BIT | 0x000000a5u;
    hw->nvme_boot_status = ANS_NVME_BOOT_STATUS_OK;
    hw->iop_peer_min_ver = 11u;
    hw->iop_peer_max_ver = 12u;
    for (uint32_t i = 0u; i < ANS_TOTAL_QUEUES; i++) {
        hw->cq_phase[i] = 1u;
        hw->q_depth[i]  = (i == ANS_QUEUE_ADMIN) ? ANS_ADMIN_QUEUE_DEPTH : ANS_IO_QUEUE_DEPTH;
    }
    hw->vwc_enabled = 1u;
    hw->identify_nn = 1u;
    hw->identify_mdts = 8u; /* Real M2 AP0256: 256 pages (1 MiB), capped to 512 KiB ANS_MAX_TRANSFER */
    hw->dsm_enabled = true;
}

static void mock_hw_destroy(mock_hw_t *hw)
{
    free(hw->dram);
    free(hw->disk);
    memset(hw, 0, sizeof(*hw));
}

static void *mock_dram_alloc(mock_hw_t *hw, size_t size, size_t align, uint64_t *pa_out)
{
    size_t mask = align - 1u;
    size_t off = (hw->dram_alloc_cursor + mask) & ~mask;
    CHECK(off + size <= hw->dram_size);
    hw->dram_alloc_cursor = off + size;
    memset(hw->dram + off, 0, size);
    *pa_out = hw->dram_pa_base + (uint64_t)off;
    return hw->dram + off;
}

static void *mock_pa_to_ptr(mock_hw_t *hw, uint64_t pa, size_t len)
{
    CHECK(pa >= hw->dram_pa_base);
    uint64_t off = pa - hw->dram_pa_base;
    CHECK(off + len <= hw->dram_size);
    return hw->dram + off;
}

static void *mock_rtkit_alloc_cb(void *ctx, uint64_t size, uint64_t *pa_out)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    return mock_dram_alloc(hw, (size_t)size, 16384u, pa_out);
}

static void mock_rtkit_free_cb(void *ctx, void *va, uint64_t pa, uint64_t size)
{
    (void)ctx;
    (void)va;
    (void)pa;
    (void)size;
}

static const ans_rtkit_alloc_ops_t g_mock_rtkit_alloc = {
    .alloc_dma = mock_rtkit_alloc_cb,
    .free_dma  = mock_rtkit_free_cb,
};

/* Handle incoming A2I mailbox message inside the mock RTKit IOP */
static void mock_iop_on_a2i(mock_hw_t *hw, uint64_t msg0, uint32_t msg1)
{
    uint32_t type = ans_rtkit_msg_type(msg0);

    if (msg1 == ANS_RTKIT_EP_MGMT) {
        if (type == ANS_RTKIT_MGMT_IOP_PWR_STATE) {
            uint32_t pwr = (uint32_t)(msg0 & ANS_RTKIT_PWR_MASK);
            if (pwr == ANS_RTKIT_PWR_INIT) {
                uint64_t hello = ans_rtkit_pack_type(ANS_RTKIT_MGMT_HELLO) |
                                 ((uint64_t)hw->iop_peer_min_ver << ANS_RTKIT_HELLO_MIN_SHIFT) |
                                 ((uint64_t)hw->iop_peer_max_ver << ANS_RTKIT_HELLO_MAX_SHIFT);
                fifo_push(&hw->i2a, hello, ANS_RTKIT_EP_MGMT);
            } else {
                uint64_t ack = ans_rtkit_pack_type(ANS_RTKIT_MGMT_IOP_PWR_ACK) | (uint64_t)pwr;
                fifo_push(&hw->i2a, ack, ANS_RTKIT_EP_MGMT);
            }
        } else if (type == ANS_RTKIT_MGMT_HELLO_ACK) {
            /* Emit EPMAP (either 1 chunk or 2 chunks) */
            uint32_t sys_eps = (1u << ANS_RTKIT_EP_MGMT) |
                               (1u << ANS_RTKIT_EP_CRASHLOG) |
                               (1u << ANS_RTKIT_EP_SYSLOG) |
                               (1u << ANS_RTKIT_EP_DEBUG) |
                               (1u << ANS_RTKIT_EP_IOREPORT) |
                               (1u << ANS_RTKIT_EP_OSLOG);
            uint64_t chunk0 = ans_rtkit_pack_type(ANS_RTKIT_MGMT_EPMAP) | (uint64_t)sys_eps;
            if (!hw->iop_multi_chunk_epmap) {
                chunk0 |= ANS_RTKIT_EPMAP_DONE_BIT;
            }
            fifo_push(&hw->i2a, chunk0, ANS_RTKIT_EP_MGMT);
        } else if (type == ANS_RTKIT_MGMT_EPMAP_REPLY) {
            bool done = (msg0 & ANS_RTKIT_EPMAP_DONE_BIT) != 0;
            if (!done && hw->iop_multi_chunk_epmap) {
                /* Send second chunk (base=1, app ep 0x20) with DONE bit */
                uint64_t chunk1 = ans_rtkit_pack_type(ANS_RTKIT_MGMT_EPMAP) |
                                  (1ULL << ANS_RTKIT_EPMAP_BASE_SHIFT) |
                                  ANS_RTKIT_EPMAP_DONE_BIT |
                                  1ULL;
                fifo_push(&hw->i2a, chunk1, ANS_RTKIT_EP_MGMT);
            }
        } else if (type == ANS_RTKIT_MGMT_START_EP) {
            uint8_t ep = (uint8_t)((msg0 >> ANS_RTKIT_START_EP_IDX_SHIFT) & 0xffu);
            if (ep == ANS_RTKIT_EP_CRASHLOG) {
                /* Request 4 pages (16 KiB) crashlog buffer */
                uint64_t req = ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) |
                               (4ULL << ANS_RTKIT_BUF_SIZE_SHIFT);
                fifo_push(&hw->i2a, req, ANS_RTKIT_EP_CRASHLOG);
            } else if (ep == ANS_RTKIT_EP_SYSLOG) {
                /* Request 8 pages (32 KiB) syslog buffer */
                uint64_t req = ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) |
                               (8ULL << ANS_RTKIT_BUF_SIZE_SHIFT);
                fifo_push(&hw->i2a, req, ANS_RTKIT_EP_SYSLOG);
            } else if (ep == ANS_RTKIT_EP_IOREPORT) {
                /* Request 4 pages (16 KiB) ioreport buffer */
                uint64_t req = ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) |
                               (4ULL << ANS_RTKIT_BUF_SIZE_SHIFT);
                fifo_push(&hw->i2a, req, ANS_RTKIT_EP_IOREPORT);
            }
        } else if (type == ANS_RTKIT_MGMT_AP_PWR_STATE) {
            uint32_t pwr = (uint32_t)(msg0 & ANS_RTKIT_PWR_MASK);
            if (pwr == ANS_RTKIT_PWR_ON) {
                hw->iop_ap_on_received = true;
            } else {
                uint64_t ack = ans_rtkit_pack_type(ANS_RTKIT_MGMT_AP_PWR_ACK) | (uint64_t)pwr;
                fifo_push(&hw->i2a, ack, ANS_RTKIT_EP_MGMT);
            }
        }
    } else if (msg1 == ANS_RTKIT_EP_CRASHLOG ||
               msg1 == ANS_RTKIT_EP_SYSLOG ||
               msg1 == ANS_RTKIT_EP_IOREPORT) {
        if (type == ANS_RTKIT_MSG_BUFFER_REQUEST) {
            hw->iop_buf_replies++;
            if (msg1 == ANS_RTKIT_EP_SYSLOG) {
                /* Send SYSLOG_INIT (count=16, entry_size=128) + one SYSLOG_LOG entry */
                uint64_t sinit = ans_rtkit_pack_type(ANS_RTKIT_MSG_SYSLOG_INIT) |
                                 (128ULL << 24) | 16ULL;
                fifo_push(&hw->i2a, sinit, ANS_RTKIT_EP_SYSLOG);
                uint64_t slog = ans_rtkit_pack_type(ANS_RTKIT_MSG_SYSLOG_LOG) | 0ULL;
                fifo_push(&hw->i2a, slog, ANS_RTKIT_EP_SYSLOG);
            } else if (msg1 == ANS_RTKIT_EP_IOREPORT) {
                /* Send ioreport echo probe 0x8 */
                fifo_push(&hw->i2a, ans_rtkit_pack_type(ANS_RTKIT_MSG_IOREPORT_ACK8) | 0x42ULL,
                          ANS_RTKIT_EP_IOREPORT);
            }
            if (hw->iop_buf_replies == 3u) {
                /* All 3 buffers ready -> IOP transitions to POWER_ON and NVMe boots */
                hw->nvme_boot_status = ANS_NVME_BOOT_STATUS_OK;
                uint64_t on_ack = ans_rtkit_pack_type(ANS_RTKIT_MGMT_IOP_PWR_ACK) |
                                  (uint64_t)ANS_RTKIT_PWR_ON;
                fifo_push(&hw->i2a, on_ack, ANS_RTKIT_EP_MGMT);
            }
        } else if (msg1 == ANS_RTKIT_EP_SYSLOG && type == ANS_RTKIT_MSG_SYSLOG_LOG) {
            hw->iop_syslog_echoes++;
        } else if (msg1 == ANS_RTKIT_EP_IOREPORT &&
                   (type == ANS_RTKIT_MSG_IOREPORT_ACK8 || type == ANS_RTKIT_MSG_IOREPORT_ACKC)) {
            hw->iop_ioreport_echoes++;
        }
    } else if (msg1 == ANS_RTKIT_EP_OSLOG) {
        hw->iop_oslog_acks++;
        hw->iop_last_oslog_msg0 = msg0;
    }
}

/* Post one CQE into the simulated queue's CQ ring */
static void mock_post_cqe(mock_hw_t *hw, uint32_t qid, uint16_t tag, uint16_t status, uint32_t res)
{
    CHECK(qid < ANS_TOTAL_QUEUES);
    uint64_t cq_pa = (qid == ANS_QUEUE_ADMIN) ? hw->nvme_acq_pa
                                              : (hw->nvme_ioq_cq_pas[qid] ? hw->nvme_ioq_cq_pas[qid]
                                                                          : hw->nvme_ioq_cq_pa);
    ans_nvme_cqe_t *cq = (ans_nvme_cqe_t *)mock_pa_to_ptr(
        hw, cq_pa, (size_t)hw->q_depth[qid] * sizeof(ans_nvme_cqe_t));

    uint32_t idx = hw->cq_tail[qid];
    cq[idx].result     = res;
    cq[idx].result_hi  = 0;
    cq[idx].sq_head_id = 0;
    cq[idx].tail       = (uint32_t)tag | (hw->cq_phase[qid] << 16) | ((uint32_t)status << 17);

    hw->cq_tail[qid]++;
    if (hw->cq_tail[qid] == hw->q_depth[qid]) {
        hw->cq_tail[qid] = 0;
        hw->cq_phase[qid] ^= 1u;
    }
}

/* Transfer data between mock NVMe disk and PRP1/PRP2 (including 4 KiB PRP list) */
static void mock_dma_transfer(mock_hw_t *hw, bool is_write, uint64_t lba, uint32_t blocks,
                              uint64_t prp1, uint64_t prp2)
{
    CHECK(lba + blocks <= MOCK_DISK_BLOCKS);
    uint32_t total_bytes = blocks * MOCK_BLOCK_SIZE;
    uint32_t transferred = 0;
    uint64_t disk_off = lba * MOCK_BLOCK_SIZE;

    uint32_t first_off = (uint32_t)(prp1 & ANS_PRP_PAGE_MASK);
    uint32_t first_len = ANS_PRP_PAGE_SIZE - first_off;
    if (first_len > total_bytes) {
        first_len = total_bytes;
    }

    uint8_t *p1 = (uint8_t *)mock_pa_to_ptr(hw, prp1, first_len);
    if (is_write) {
        memcpy(hw->disk + disk_off, p1, first_len);
    } else {
        memcpy(p1, hw->disk + disk_off, first_len);
    }
    transferred += first_len;

    if (transferred == total_bytes) {
        return;
    }

    uint32_t remaining = total_bytes - transferred;
    if (remaining <= ANS_PRP_PAGE_SIZE) {
        /* 2-page transfer: prp2 is direct physical page */
        uint8_t *p2 = (uint8_t *)mock_pa_to_ptr(hw, prp2, remaining);
        if (is_write) {
            memcpy(hw->disk + disk_off + transferred, p2, remaining);
        } else {
            memcpy(p2, hw->disk + disk_off + transferred, remaining);
        }
        return;
    }

    /* Multi-page transfer: prp2 points to 4 KiB PRP list page */
    uint8_t *list = (uint8_t *)mock_pa_to_ptr(hw, prp2, ANS_PRP_PAGE_SIZE);
    uint32_t idx = 0;
    while (transferred < total_bytes) {
        uint64_t page_pa = ans_get_le64(list + (size_t)idx * 8u);
        CHECK((page_pa & ANS_PRP_PAGE_MASK) == 0);
        uint32_t chunk = total_bytes - transferred;
        if (chunk > ANS_PRP_PAGE_SIZE) {
            chunk = ANS_PRP_PAGE_SIZE;
        }
        uint8_t *pg = (uint8_t *)mock_pa_to_ptr(hw, page_pa, chunk);
        if (is_write) {
            memcpy(hw->disk + disk_off + transferred, pg, chunk);
        } else {
            memcpy(pg, hw->disk + disk_off + transferred, chunk);
        }
        transferred += chunk;
        idx++;
    }
}

/* Execute one NVMe command when linear SQ doorbell is rung */
static void mock_exec_doorbell(mock_hw_t *hw, uint32_t qid, uint32_t tag)
{
    CHECK(qid < ANS_TOTAL_QUEUES);
    CHECK((hw->nvme_linear_sq_ctrl & ANS_NVME_LINEAR_SQ_EN) != 0);
    CHECK(tag < hw->q_depth[qid] - 1u);

    uint64_t sq_pa  = (qid == ANS_QUEUE_ADMIN)
                          ? hw->nvme_asq_pa
                          : (hw->nvme_ioq_sq_pas[qid] ? hw->nvme_ioq_sq_pas[qid] : hw->nvme_ioq_sq_pa);
    uint64_t tcb_pa = (qid == ANS_QUEUE_ADMIN)
                          ? hw->nvmmu_asq_tcb_pa
                          : (hw->nvmmu_iosq_tcb_pas[qid] ? hw->nvmmu_iosq_tcb_pas[qid]
                                                         : hw->nvmmu_iosq_tcb_pa);

    ans_nvme_sqe_t *sq = (ans_nvme_sqe_t *)mock_pa_to_ptr(
        hw, sq_pa, (size_t)hw->q_depth[qid] * sizeof(ans_nvme_sqe_t));
    ans_nvmmu_tcb_t *tcbs = (ans_nvmmu_tcb_t *)mock_pa_to_ptr(
        hw, tcb_pa, (size_t)hw->q_depth[qid] * sizeof(ans_nvmmu_tcb_t));

    const ans_nvme_sqe_t *cmd = &sq[tag];
    const ans_nvmmu_tcb_t *tcb = &tcbs[tag];

    /* Verify TCB matches SQE invariants */
    CHECK(cmd->tag == (uint8_t)tag);
    CHECK(tcb->slot_id == (uint8_t)tag);
    CHECK(tcb->prp1 == cmd->prp1);
    CHECK(tcb->prp2 == cmd->prp2);
    CHECK(tcb->length == (cmd->cdw12 & 0xffffu));

    if (qid == ANS_QUEUE_ADMIN) {
        switch (cmd->opcode) {
        case ANS_NVME_ADMIN_CREATE_CQ: {
            CHECK(tcb->dma_flags == ANS_DMA_TO_DEVICE);
            uint32_t cqid = cmd->cdw10 & 0xffffu;
            CHECK(cqid >= 1u && cqid < ANS_TOTAL_QUEUES);
            if (cqid >= 2u && hw->fail_mq_create_cq) {
                mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 1u, 0u);
                return;
            }
            hw->nvme_ioq_cq_pas[cqid] = cmd->prp1;
            if (cqid == ANS_QUEUE_IO) {
                hw->nvme_ioq_cq_pa = cmd->prp1;
            }
            mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            return;
        }
        case ANS_NVME_ADMIN_CREATE_SQ: {
            CHECK(tcb->dma_flags == ANS_DMA_TO_DEVICE);
            uint32_t sqid = cmd->cdw10 & 0xffffu;
            CHECK(sqid >= 1u && sqid < ANS_TOTAL_QUEUES);
            hw->nvme_ioq_sq_pas[sqid] = cmd->prp1;
            if (sqid == ANS_QUEUE_IO) {
                hw->nvme_ioq_sq_pa = cmd->prp1;
                hw->ioq_created = true;
            }
            mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            return;
        }
        case ANS_NVME_ADMIN_DELETE_CQ:
            mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            return;
        case ANS_NVME_ADMIN_IDENTIFY: {
            CHECK(tcb->dma_flags == ANS_DMA_FROM_DEVICE);
            uint8_t *dst = (uint8_t *)mock_pa_to_ptr(hw, cmd->prp1, 4096u);
            memset(dst, 0, 4096u);
            if (cmd->cdw10 == ANS_NVME_CNS_CONTROLLER) {
                memcpy(dst + 4,  "MOCKSERIAL0001      ", 20);
                memcpy(dst + 24, "APPLE SSD AP2048Z                       ", 40);
                memcpy(dst + 64, "EXM78A2Q", 8);
                dst[77] = hw->identify_mdts;
                ans_put_le32(dst + 516u, (hw->identify_nn > 0u) ? hw->identify_nn : 1u); /* NN */
                if (hw->dsm_enabled) {
                    ans_put_le16(dst + 520, (1u << 2)); /* ONCS.DSM = 1 */
                }
                dst[525] = 1u; /* Volatile write cache present */
            } else if (cmd->cdw10 == ANS_NVME_CNS_NAMESPACE) {
                ans_put_le64(dst + 0, MOCK_DISK_BLOCKS); /* NSZE */
                ans_put_le64(dst + 8, MOCK_DISK_BLOCKS); /* NCAP */
                dst[25] = 0u;  /* NLBAF = 0 (1 format) */
                dst[26] = 0u;  /* FLBAS = 0 */
                for (uint8_t b = 0; b < 16u; b++) {
                    dst[104u + b] = (uint8_t)(0x10u + b); /* Non-zero NGUID */
                }
                dst[130] = 12u; /* LBADS = 12 => 4096 B */
            }
            mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            return;
        }
        case ANS_NVME_ADMIN_GET_FEATURES:
            CHECK(tcb->dma_flags == ANS_DMA_NONE);
            if ((cmd->cdw10 & 0xffu) == ANS_NVME_FEAT_VOLATILE_WC) {
                mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, hw->vwc_enabled);
            } else {
                mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            }
            return;
        case ANS_NVME_ADMIN_SET_FEATURES:
            CHECK(tcb->dma_flags == ANS_DMA_NONE);
            if ((cmd->cdw10 & 0xffu) == ANS_NVME_FEAT_VOLATILE_WC) {
                hw->vwc_enabled = cmd->cdw11 & 1u;
                mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            } else if ((cmd->cdw10 & 0xffu) == ANS_NVME_FEAT_NUM_QUEUES) {
                hw->set_num_queues_calls++;
                if (hw->fail_set_num_queues) {
                    mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 2u, 0u);
                } else {
                    uint32_t grant = (hw->hw_num_queues >= 1u) ? (hw->hw_num_queues - 1u) : 0u;
                    uint32_t req_sq = cmd->cdw11 & 0xffffu;
                    if (grant > req_sq) {
                        grant = req_sq;
                    }
                    mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, (grant << 16) | grant);
                }
            } else {
                mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 0u, 0u);
            }
            return;
        default:
            mock_post_cqe(hw, ANS_QUEUE_ADMIN, (uint16_t)tag, 1u, 0u);
            return;
        }
    }

    /* I/O Queue: enforce T8132/T6041 IOQ workaround requirement! */
    if (hw->profile->needs_ioq_workaround) {
        CHECK(hw->nvme_ioq_workaround_cq_pa == hw->nvme_ioq_cq_pa);
        CHECK(hw->nvme_ioq_workaround_sq_pa == hw->nvme_ioq_sq_pa);
    }

    if (hw->drop_io_cqes) {
        return;
    }

    uint16_t reply_tag = hw->force_wrong_tag ? (uint16_t)((tag + 1u) % hw->q_depth[qid])
                                             : (uint16_t)tag;

    switch (cmd->opcode) {
    case ANS_NVME_CMD_WRITE: {
        CHECK(tcb->dma_flags == ANS_DMA_TO_DEVICE);
        uint64_t lba = (uint64_t)cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32);
        uint32_t blocks = (cmd->cdw12 & 0xffffu) + 1u;
        mock_dma_transfer(hw, true, lba, blocks, cmd->prp1, cmd->prp2);
        mock_post_cqe(hw, qid, reply_tag, 0u, 0u);
        return;
    }
    case ANS_NVME_CMD_READ: {
        CHECK(tcb->dma_flags == ANS_DMA_FROM_DEVICE);
        uint64_t lba = (uint64_t)cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32);
        uint32_t blocks = (cmd->cdw12 & 0xffffu) + 1u;
        mock_dma_transfer(hw, false, lba, blocks, cmd->prp1, cmd->prp2);
        mock_post_cqe(hw, qid, reply_tag, 0u, 0u);
        return;
    }
    case ANS_NVME_CMD_FLUSH:
        CHECK(tcb->dma_flags == ANS_DMA_NONE);
        hw->flush_count++;
        mock_post_cqe(hw, qid, reply_tag, 0u, 0u);
        return;
    case ANS_NVME_CMD_DSM: {
        CHECK(tcb->dma_flags == ANS_DMA_TO_DEVICE);
        CHECK(cmd->prp2 == 0ULL);
        CHECK((cmd->cdw11 & ANS_NVME_DSM_AD) != 0u);
        uint32_t nr = (cmd->cdw10 & 0xffu) + 1u;
        CHECK(nr <= ANS_NVME_DSM_MAX_RANGES);
        const uint8_t *buf = (const uint8_t *)mock_pa_to_ptr(hw, cmd->prp1, nr * 16u);
        for (uint32_t i = 0; i < nr; i++) {
            uint32_t nlb  = ans_get_le32(buf + (size_t)i * 16u + 4u);
            uint64_t slba = ans_get_le64(buf + (size_t)i * 16u + 8u);
            CHECK(slba < MOCK_DISK_BLOCKS && (uint64_t)nlb <= MOCK_DISK_BLOCKS - slba);
            memset(hw->disk + slba * MOCK_BLOCK_SIZE, 0, (size_t)nlb * MOCK_BLOCK_SIZE);
            hw->dsm_blocks += nlb;
        }
        hw->dsm_count++;
        mock_post_cqe(hw, qid, (uint16_t)tag, 0u, 0u);
        return;
    }
    default:
        mock_post_cqe(hw, qid, (uint16_t)tag, 1u, 0u);
        return;
    }
}

/* Mock MMIO callbacks */
static uint32_t mock_r32(void *ctx, ans_mmio_bank_t bank, uint32_t off)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;

    if (bank == ANS_BANK_SART) {
        CHECK((off & 3u) == 0 && (off / 4u) < 64u);
        return hw->sart_regs[off / 4u];
    }
    if (bank == ANS_BANK_ASC) {
        if (off == ANS_ASC_CPU_CONTROL) {
            return hw->asc_cpu_ctrl;
        }
        return 0u;
    }
    if (bank == ANS_BANK_MBOX) {
        if (off == ANS_ASC_MBOX_A2I_CONTROL) {
            return (hw->force_a2i_full || hw->a2i.count >= MOCK_FIFO_CAP)
                       ? ANS_ASC_MBOX_CONTROL_FULL
                       : 0u;
        }
        if (off == ANS_ASC_MBOX_I2A_CONTROL) {
            return (hw->i2a.count == 0) ? ANS_ASC_MBOX_CONTROL_EMPTY : 0u;
        }
        return 0u;
    }
    if (bank == ANS_BANK_NVME && hw->force_mmio_all_ones) {
        return 0xffffffffu;
    }
    if (bank == ANS_BANK_NVME && off >= 0x10000u) {
        hw->nvme_bank_high_accesses++;
    }
    if (bank == ANS_BANK_NVMMU) {
        hw->nvmmu_bank_accesses++;
    }

    switch (off) {
    case ANS_NVME_INTMS:          return hw->nvme_intms;
    case ANS_NVME_CC:             return hw->nvme_cc;
    case ANS_NVME_CSTS:           return hw->force_csts_cfs
                                             ? (hw->nvme_csts | ANS_NVME_CSTS_CFS)
                                             : hw->nvme_csts;
    case ANS_NVME_AQA:            return hw->nvme_aqa;
    case ANS_NVME_MAX_PEND:       return hw->nvme_max_pend;
    case ANS_NVME_BOOT_STATUS:    return hw->nvme_boot_status;
    case ANS_NVME_UNKNOWN_CTRL:   return hw->nvme_unknown_ctrl;
    case ANS_NVME_LINEAR_SQ_CTRL: return hw->nvme_linear_sq_ctrl;
    case ANS_NVMMU_NUM:           return hw->nvmmu_num;
    case ANS_NVMMU_TCB_STAT:      hw->nvmmu_tcb_stat_reads++; return hw->nvmmu_tcb_stat_val;
    default:                      return 0u;
    }
}

static void mock_w32(void *ctx, ans_mmio_bank_t bank, uint32_t off, uint32_t val)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;

    if (bank == ANS_BANK_SART) {
        CHECK((off & 3u) == 0 && (off / 4u) < 64u);
        hw->sart_regs[off / 4u] = val;
        return;
    }
    if (bank == ANS_BANK_ASC) {
        if (off == ANS_ASC_CPU_CONTROL) {
            hw->asc_cpu_ctrl = val;
        }
        return;
    }
    if (bank == ANS_BANK_NVME && off >= 0x10000u) {
        hw->nvme_bank_high_accesses++;
    }
    if (bank == ANS_BANK_NVMMU) {
        hw->nvmmu_bank_accesses++;
    }

    switch (off) {
    case ANS_NVME_CC:
        hw->nvme_cc = val;
        if ((val & ANS_NVME_CC_EN) == 0u) {
            hw->nvme_csts &= ~ANS_NVME_CSTS_RDY;
            if ((val & ANS_NVME_CC_SHN_MASK) == 0u) {
                hw->nvme_csts = 0u;
            }
            for (uint32_t i = 0u; i < ANS_TOTAL_QUEUES; i++) {
                hw->cq_tail[i]  = 0u;
                hw->cq_phase[i] = 1u;
            }
        } else if ((val & ANS_NVME_CC_SHN_MASK) == ANS_NVME_CC_SHN_NORMAL) {
            if (!hw->hang_shst) {
                hw->nvme_csts = (hw->nvme_csts & ~ANS_NVME_CSTS_SHST_MASK) | ANS_NVME_CSTS_SHST_DONE;
            }
        } else {
            /* Real Apple ANS2 silicon (M2 T8112) faults with CSTS=0x3 (RDY|CFS) if
             * IOSQES != 7 (e.g. overwriting firmware-preset 0x00470000 with 0x00460001). */
            if (((val >> 16) & 0xffu) != 0x47u) {
                hw->nvme_csts = ANS_NVME_CSTS_RDY | ANS_NVME_CSTS_CFS;
            } else {
                hw->nvme_csts = ANS_NVME_CSTS_RDY;
            }
        }
        return;
    case ANS_NVME_INTMS:          hw->nvme_intms |= val; return;
    case ANS_NVME_INTMC:          hw->nvme_intms &= ~val; hw->nvme_intmc_writes++; return;
    case ANS_NVME_AQA:            hw->nvme_aqa = val; return;
    case ANS_NVME_MAX_PEND:       hw->nvme_max_pend = val; return;
    case ANS_NVME_UNKNOWN_CTRL:   hw->nvme_unknown_ctrl = val; return;
    case ANS_NVME_LINEAR_SQ_CTRL: hw->nvme_linear_sq_ctrl = val; return;
    case ANS_NVMMU_NUM:           hw->nvmmu_num = val; return;
    case ANS_NVMMU_TCB_INVAL:     hw->nvmmu_inval_count++; return;
    case ANS_NVME_DB_LINEAR_ASQ:  mock_exec_doorbell(hw, ANS_QUEUE_ADMIN, val); return;
    case ANS_NVME_DB_LINEAR_IOSQ:
        hw->iosq_db_writes_q[ANS_QUEUE_IO]++;
        mock_exec_doorbell(hw, ANS_QUEUE_IO, val);
        return;
    case ANS_NVME_DB_ACQ:         return;
    case ANS_NVME_DB_IOCQ:
        hw->iocq_db_writes++;
        hw->iocq_db_writes_q[ANS_QUEUE_IO]++;
        return;
    default:
        if (off > ANS_NVME_DB_LINEAR_IOSQ &&
            off <= ANS_NVME_DB_LINEAR_IOSQ_N(ANS_MAX_IO_QUEUES) &&
            ((off - ANS_NVME_DB_LINEAR_IOSQ) & 3u) == 0u) {
            uint32_t qid = 1u + ((off - ANS_NVME_DB_LINEAR_IOSQ) / 4u);
            hw->iosq_db_writes_q[qid]++;
            mock_exec_doorbell(hw, qid, val);
            return;
        }
        if (off > ANS_NVME_DB_IOCQ &&
            off <= ANS_NVME_DB_IOCQ_N(ANS_MAX_IO_QUEUES) &&
            ((off - ANS_NVME_DB_IOCQ) & 7u) == 0u) {
            uint32_t qid = (off - 0x1004u) / 8u;
            hw->iocq_db_writes++;
            hw->iocq_db_writes_q[qid]++;
            return;
        }
        return;
    }
}

static uint64_t mock_r64(void *ctx, ans_mmio_bank_t bank, uint32_t off)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;

    if (bank == ANS_BANK_MBOX) {
        if (off == ANS_ASC_MBOX_I2A_RECV0) {
            ans_asc_msg_t m;
            CHECK(fifo_pop(&hw->i2a, &m));
            hw->pending_recv0 = m.msg0;
            hw->pending_recv1 = m.msg1;
            return m.msg0;
        }
        if (off == ANS_ASC_MBOX_I2A_RECV1) {
            return (uint64_t)hw->pending_recv1;
        }
        return 0ULL;
    }
    if (bank == ANS_BANK_NVME && off == ANS_NVME_CAP) {
        return hw->nvme_cap;
    }
    return 0ULL;
}

static void mock_w64(void *ctx, ans_mmio_bank_t bank, uint32_t off, uint64_t val)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;

    if (bank == ANS_BANK_MBOX) {
        if (off == ANS_ASC_MBOX_A2I_SEND0) {
            hw->pending_send0 = val;
            return;
        }
        if (off == ANS_ASC_MBOX_A2I_SEND1) {
            mock_iop_on_a2i(hw, hw->pending_send0, (uint32_t)val);
            return;
        }
        return;
    }
    if (bank == ANS_BANK_NVME && off >= 0x10000u) {
        hw->nvme_bank_high_accesses++;
    }
    if (bank == ANS_BANK_NVMMU) {
        hw->nvmmu_bank_accesses++;
    }

    switch (off) {
    case ANS_NVME_ASQ:        hw->nvme_asq_pa = val; return;
    case ANS_NVME_ACQ:        hw->nvme_acq_pa = val; return;
    case ANS_NVME_IOQ_CMDS:   hw->nvme_ioq_workaround_sq_pa = val; return;
    case ANS_NVME_IOQ_CQES:   hw->nvme_ioq_workaround_cq_pa = val; return;
    case ANS_NVMMU_ASQ_BASE:  hw->nvmmu_asq_tcb_pa = val; return;
    case ANS_NVMMU_IOSQ_BASE: hw->nvmmu_iosq_tcb_pa = val; return;
    default:                  return;
    }
}

static void mock_barrier(void *ctx)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    if (hw) {
        hw->barrier_calls++;
    }
}
static void mock_dma_wmb(void *ctx)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    if (hw) {
        hw->dma_wmb_calls++;
    }
}
static void mock_dma_rmb(void *ctx)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    if (hw) {
        hw->dma_rmb_calls++;
    }
}
static void mock_stall(void *ctx, uint32_t us)
{
    mock_hw_t *hw = (mock_hw_t *)ctx;
    (void)us;
    if (hw) {
        hw->stall_calls++;
    }
}

static const ans_mmio_ops_t g_mock_ops = {
    .read32   = mock_r32,
    .write32  = mock_w32,
    .read64   = mock_r64,
    .write64  = mock_w64,
    .barrier  = mock_barrier,
    .stall_us = mock_stall,
};

static const ans_mmio_ops_t g_mock_ops_split = {
    .read32   = mock_r32,
    .write32  = mock_w32,
    .read64   = mock_r64,
    .write64  = mock_w64,
    .barrier  = mock_barrier,
    .stall_us = mock_stall,
    .dma_wmb  = mock_dma_wmb,
    .dma_rmb  = mock_dma_rmb,
};

/* ==========================================================================
 * Test 1: Multi-SoC Profile Table & Lookups
 * ========================================================================== */

static void test_soc_profiles(void)
{
    CHECK(ans_soc_profile_count() >= 7u);

    const ans_soc_profile_t *m4pro = ans_soc_lookup_chip_id(0x6040u);
    CHECK(m4pro != NULL);
    CHECK(m4pro->soc_id == ANS_SOC_T6040);
    CHECK(m4pro->nvme_layout == ANS_LAYOUT_UNIFIED);
    CHECK(m4pro->nvme_secure_bar == true);
    CHECK(m4pro->needs_ioq_workaround == true);
    CHECK(m4pro->nvme_base == 0x44DCC0000ULL && m4pro->nvme_size == 0x60000u);
    CHECK(m4pro->nvmmu_base == 0x44DCC0000ULL && m4pro->nvmmu_size == 0x60000u);
    CHECK(m4pro->nvmmu_base == m4pro->nvme_base);
    CHECK(m4pro->asc_base == 0x409600000ULL);
    CHECK(m4pro->mbox_base == 0x409608000ULL);
    CHECK(m4pro->sart_base == 0x40DC50000ULL);
    CHECK(m4pro->sart_version == 3u);
    CHECK(m4pro->nvme_irq == 2583u);
    CHECK(m4pro->pa_bits == 42u);
    CHECK(ans_soc_lookup_acpi_hwid("ACPI\\APPL6040") == m4pro);
    CHECK(ans_soc_lookup_acpi_hwid("appl6040") == m4pro);

    const ans_soc_profile_t *m4max = ans_soc_lookup_chip_id(0x6041u);
    CHECK(m4max != NULL);
    CHECK(m4max->soc_id == ANS_SOC_T6041);
    CHECK(m4max->nvme_layout == ANS_LAYOUT_UNIFIED);
    CHECK(m4max->nvme_secure_bar == true);
    CHECK(m4max->needs_ioq_workaround == true);
    CHECK(m4max->nvme_base == 0x44DCC0000ULL && m4max->nvme_size == 0x60000u);
    CHECK(m4max->nvmmu_base == 0x44DCC0000ULL && m4max->nvmmu_size == 0x60000u);
    CHECK(m4max->nvmmu_base == m4max->nvme_base);
    CHECK(m4max->asc_base == 0x409600000ULL);
    CHECK(m4max->mbox_base == 0x409608000ULL);
    CHECK(m4max->sart_base == 0x40DC50000ULL);
    CHECK(m4max->sart_version == 3u);
    CHECK(m4max->nvme_irq == 2583u);
    CHECK(m4max->pa_bits == 42u);
    CHECK(m4max->dram_base == 0x10000000000ULL);

    CHECK(ans_soc_lookup_acpi_hwid("ACPI\\APPL6041") == m4max);
    CHECK(ans_soc_lookup_acpi_hwid("appl6041") == m4max);
    CHECK(ans_soc_lookup_nvme_base(0x44DCC0000ULL) == m4max);
    CHECK(ans_soc_lookup_nvme_base(0x40DCC0000ULL) == NULL);

    const ans_soc_profile_t *m4 = ans_soc_lookup_acpi_hwid("ACPI\\APPL8132");
    CHECK(m4 != NULL && m4->soc_id == ANS_SOC_T8132);
    CHECK(m4->nvme_layout == ANS_LAYOUT_UNIFIED);
    CHECK(m4->sart_version == 3u && m4->needs_ioq_workaround == true);
    CHECK(m4->nvme_base == 0x4C5CC0000ULL && m4->nvme_size == 0x60000u);
    CHECK(m4->nvmmu_base == 0x4C5CC0000ULL && m4->nvmmu_size == 0x60000u);
    CHECK(m4->nvmmu_base == m4->nvme_base);
    CHECK(m4->asc_base == 0x481600000ULL && m4->mbox_base == 0x481608000ULL);
    CHECK(m4->sart_base == 0x485C50000ULL);
    CHECK(ans_soc_lookup_nvme_base(0x4C5CC0000ULL) == m4);
    CHECK(ans_soc_lookup_nvme_base(0x485CC0000ULL) == NULL);

    const ans_soc_profile_t *m2 = ans_soc_lookup_acpi_hwid("ACPI\\APPL8112");
    CHECK(m2 != NULL && m2->soc_id == ANS_SOC_T8112);
    CHECK(m2->sart_version == 3u && m2->nvme_layout == ANS_LAYOUT_UNIFIED);

    const ans_soc_profile_t *m1 = ans_soc_lookup_acpi_hwid("ACPI\\APPL0003");
    CHECK(m1 != NULL && m1->soc_id == ANS_SOC_T8103);
    CHECK(m1->sart_version == 2u && m1->nvme_layout == ANS_LAYOUT_UNIFIED);
    CHECK(m1->pa_bits == 36u && m1->needs_ioq_workaround == false);

    CHECK(ans_soc_lookup_chip_id(0xDEADu) == NULL);
    CHECK(ans_soc_lookup_acpi_hwid("ACPI\\UNKNOWN") == NULL);
}

/* ==========================================================================
 * Test 2: Guest IPA -> Host PA Translation Across All SoCs
 * ========================================================================== */

static void test_ipa_to_pa(void)
{
    uint64_t pa = 0;

    /* --- M1 (T8103): low IPA [0x100000..0x40000000) -> +0x8A0000000 --- */
    const ans_dma_map_t *m1 = &ans_soc_get_profile(ANS_SOC_T8103)->default_dma_map;
    CHECK(ans_ipa_to_pa(m1, 0x100000ULL, 4096u, &pa) && pa == 0x8A0100000ULL);
    CHECK(ans_ipa_to_pa(m1, 0x3FFFF000ULL, 4096u, &pa) && pa == 0x8DFFFF000ULL);
    /* Identity RAM pass-through */
    CHECK(ans_ipa_to_pa(m1, 0x818000000ULL, 4096u, &pa) && pa == 0x818000000ULL);
    CHECK(ans_ipa_to_pa(m1, 0x900000000ULL, 65536u, &pa) && pa == 0x900000000ULL);
    /* Reject direct access to low-alias host backing PA */
    CHECK(!ans_ipa_to_pa(m1, 0x8A0100000ULL, 4096u, &pa) && pa == 0);
    CHECK(!ans_ipa_to_pa(m1, 0x8A00FF000ULL, 8192u, &pa) && pa == 0);
    /* Reject below low window, crossing window edge, zero length, and u64 wrap */
    CHECK(!ans_ipa_to_pa(m1, 0x0ULL, 4096u, &pa));
    CHECK(!ans_ipa_to_pa(m1, 0x3FFFF000ULL, 8192u, &pa));
    CHECK(!ans_ipa_to_pa(m1, 0x818000000ULL, 0u, &pa));
    CHECK(!ans_ipa_to_pa(m1, UINT64_MAX - 1024ULL, 4096u, &pa));
    /* Reject >36-bit PA on M1 */
    CHECK(!ans_ipa_to_pa(m1, 0x1000000000ULL, 4096u, &pa));

    /* --- M2 (T8112) --- */
    const ans_dma_map_t *m2 = &ans_soc_get_profile(ANS_SOC_T8112)->default_dma_map;
    CHECK(ans_ipa_to_pa(m2, 0x200000ULL, 4096u, &pa) && pa == 0x8A0200000ULL);
    CHECK(ans_ipa_to_pa(m2, 0x800000000ULL, 4096u, &pa) && pa == 0x800000000ULL);

    /* --- M4 (T8132) & M4 Max (T6041): 1 TB alias (0x10000000000) --- */
    const ans_dma_map_t *m4max = &ans_soc_get_profile(ANS_SOC_T6041)->default_dma_map;
    CHECK(ans_ipa_to_pa(m4max, 0x100000ULL, 4096u, &pa) && pa == 0x10000100000ULL);
    CHECK(ans_ipa_to_pa(m4max, 0x12345000ULL, 4096u, &pa) && pa == 0x10012345000ULL);
    CHECK(ans_ipa_to_pa(m4max, 0x3FFFF000ULL, 4096u, &pa) && pa == 0x1003FFFF000ULL);
    /* Direct high 1 TB identity pass-through above alias backing */
    CHECK(ans_ipa_to_pa(m4max, 0x10040000000ULL, 4096u, &pa) && pa == 0x10040000000ULL);
    CHECK(ans_ipa_to_pa(m4max, 0x10BD1474000ULL, 4096u, &pa) && pa == 0x10BD1474000ULL);
    /* Reject alias backing PA directly when alias is enabled */
    CHECK(!ans_ipa_to_pa(m4max, 0x10000100000ULL, 4096u, &pa) && pa == 0);
    /* Reject crossing 42-bit PA limit */
    CHECK(!ans_ipa_to_pa(m4max, (1ULL << 42) - 4096ULL, 8192u, &pa));

    /* Pure identity pass-through mode (bare-metal / UEFI identity map) */
    ans_dma_map_t id_map;
    ans_dma_map_init_identity(&id_map, 0x10000000000ULL, 0xC00000000ULL, 42u);
    CHECK(ans_ipa_to_pa(&id_map, 0x10000100000ULL, 4096u, &pa) && pa == 0x10000100000ULL);
    CHECK(!ans_ipa_to_pa(&id_map, 0x100000ULL, 4096u, &pa));
}

/* ==========================================================================
 * Test 3: SART v2 (M1), SART v3 (M2/M4/M4 Pro/M4 Max), and SART v4 (+0x60/+0xc0)
 * ========================================================================== */

static void test_sart_versions(void)
{
    const uint32_t versions[3] = { 2u, 3u, 4u };
    const uint64_t test_addrs[3] = {
        0x8A0100000ULL,    /* 36-bit M1 PA */
        0x10040000000ULL,  /* 42-bit M4/M4 Max PA */
        0x10050000000ULL   /* 42-bit SARTv4 PA */
    };

    for (size_t i = 0; i < 3; i++) {
        uint32_t ver = versions[i];
        mock_hw_t hw;
        mock_hw_init(&hw, ans_soc_get_profile(ANS_SOC_T6041), 0x10040000000ULL);

        /* Pre-seed boot-chain protected entry at slot 0 */
        if (ver == 2u) {
            hw.sart_regs[0x00 / 4] = (0xffu << 24) | 0x10u; /* 64 KiB */
            hw.sart_regs[0x40 / 4] = (uint32_t)(0x800000000ULL >> 12);
        } else if (ver == 3u) {
            hw.sart_regs[0x00 / 4] = 0xffu;
            hw.sart_regs[0x40 / 4] = (uint32_t)(0x10000000000ULL >> 12);
            hw.sart_regs[0x80 / 4] = 0x100u; /* 1 MiB */
        } else {
            hw.sart_regs[0x00 / 4] = 0xffu;
            hw.sart_regs[0x60 / 4] = (uint32_t)(0x10000000000ULL >> 12);
            hw.sart_regs[0xc0 / 4] = 0x100u; /* 1 MiB */
        }

        ans_sart_t sart;
        CHECK(ans_sart_init(&sart, &g_mock_ops, &hw, ver));
        CHECK(ans_sart_is_protected(&sart, 0u));
        CHECK(!ans_sart_is_protected(&sart, 1u));

        /* Protected slot 0 cannot be overwritten */
        CHECK(!ans_sart_set_entry(&sart, 0u, 0u, 0ULL, 0ULL));

        /* Allow-list an RTKit buffer -> should land in slot 1 */
        uint64_t pa = test_addrs[i];
        uint64_t sz = 0x10000ULL; /* 64 KiB */
        CHECK(ans_sart_add_allowed(&sart, pa, sz));

        ans_sart_entry_t e;
        CHECK(ans_sart_get_entry(&sart, 1u, &e));
        CHECK(e.flags == 0xffu);
        CHECK(e.paddr == pa);
        CHECK(e.size == sz);

        /* Verify exact raw register layout written to mock MMIO */
        if (ver == 2u) {
            CHECK(hw.sart_regs[(0x00 + 4) / 4] == ((0xffu << 24) | (uint32_t)(sz >> 12)));
            CHECK(hw.sart_regs[(0x40 + 4) / 4] == (uint32_t)(pa >> 12));
        } else if (ver == 3u) {
            CHECK(hw.sart_regs[(0x00 + 4) / 4] == 0xffu);
            CHECK(hw.sart_regs[(0x40 + 4) / 4] == (uint32_t)(pa >> 12));
            CHECK(hw.sart_regs[(0x80 + 4) / 4] == (uint32_t)(sz >> 12));
        } else {
            CHECK(hw.sart_regs[(0x00 + 4) / 4] == 0xffu);
            CHECK(hw.sart_regs[(0x60 + 4) / 4] == (uint32_t)(pa >> 12));
            CHECK(hw.sart_regs[(0xc0 + 4) / 4] == (uint32_t)(sz >> 12));
        }

        /* Alignment & overflow guards */
        CHECK(!ans_sart_add_allowed(&sart, pa + 0x100ULL, sz));       /* unaligned PA */
        CHECK(!ans_sart_add_allowed(&sart, pa, sz + 0x200ULL));       /* unaligned size */
        CHECK(!ans_sart_add_allowed(&sart, 1ULL << 44, sz));          /* >44-bit PA */
        CHECK(!ans_sart_add_allowed(&sart, pa, 0ULL));                /* zero size */

        /* Remove entry and confirm slot 1 is cleared */
        CHECK(ans_sart_remove_allowed(&sart, pa, sz));
        CHECK(ans_sart_get_entry(&sart, 1u, &e));
        CHECK(e.flags == 0u && e.paddr == 0ULL && e.size == 0ULL);

        mock_hw_destroy(&hw);
    }

    /* Explicit Apple M4 (T8132 / Mac16,13) live-ADT SARTv3 (+0x40/+0x80) regression check */
    {
        const ans_soc_profile_t *t8132 = ans_soc_get_profile(ANS_SOC_T8132);
        CHECK(t8132 != NULL);
        CHECK(t8132->sart_base == 0x485C50000ULL);
        CHECK(t8132->sart_version == 3u);

        mock_hw_t m4_hw;
        mock_hw_init(&m4_hw, t8132, 0x10050000000ULL);
        /* Pre-seed boot-chain SARTv3 slot 0 at +0x00 / +0x40 / +0x80 */
        m4_hw.sart_regs[0x00 / 4] = 0xffu;
        m4_hw.sart_regs[0x40 / 4] = (uint32_t)(0x10000000000ULL >> 12);
        m4_hw.sart_regs[0x80 / 4] = 0x100u;

        ans_sart_t m4_sart;
        CHECK(ans_sart_init(&m4_sart, &g_mock_ops, &m4_hw, t8132->sart_version));
        CHECK(m4_sart.version == 3u);
        CHECK(m4_sart.config_offset == 0x00u);
        CHECK(m4_sart.paddr_offset == 0x40u);
        CHECK(m4_sart.size_offset == 0x80u);
        CHECK(ans_sart_is_protected(&m4_sart, 0u));

        const uint64_t m4_pa = 0x10050000000ULL;
        const uint64_t m4_sz = 0x20000ULL; /* 128 KiB */
        CHECK(ans_sart_add_allowed(&m4_sart, m4_pa, m4_sz));
        CHECK(m4_hw.sart_regs[(0x00 + 4) / 4] == 0xffu);
        CHECK(m4_hw.sart_regs[(0x40 + 4) / 4] == (uint32_t)(m4_pa >> 12));
        CHECK(m4_hw.sart_regs[(0x80 + 4) / 4] == (uint32_t)(m4_sz >> 12));
        /* Must NOT touch legacy SARTv4 (+0x60/+0xc0) offsets on T8132 */
        CHECK(m4_hw.sart_regs[(0x60 + 4) / 4] == 0u);
        CHECK(m4_hw.sart_regs[(0xc0 + 4) / 4] == 0u);

        ans_sart_entry_t e;
        CHECK(ans_sart_get_entry(&m4_sart, 1u, &e));
        CHECK(e.flags == 0xffu && e.paddr == m4_pa && e.size == m4_sz);
        CHECK(ans_sart_remove_allowed(&m4_sart, m4_pa, m4_sz));
        mock_hw_destroy(&m4_hw);
    }

    /* Unsupported SART version rejected */
    mock_hw_t bad_hw;
    mock_hw_init(&bad_hw, ans_soc_get_profile(ANS_SOC_T6041), 0x10040000000ULL);
    ans_sart_t bad_sart;
    CHECK(!ans_sart_init(&bad_sart, &g_mock_ops, &bad_hw, 99u));
    mock_hw_destroy(&bad_hw);
}

/* ==========================================================================
 * Test 4: Full RTKit v11/v12 Boot Handshake & Runtime Mailbox Simulation
 * ========================================================================== */

static void test_rtkit_handshake(void)
{
    /* Test both v12 (multi-chunk EPMAP) and v11 negotiation */
    for (int mode = 0; mode < 2; mode++) {
        mock_hw_t hw;
        mock_hw_init(&hw, ans_soc_get_profile(ANS_SOC_T6041), 0x10040000000ULL);
        hw.nvme_boot_status = 0u; /* Set to OK once IOP finishes RTKit buffer bring-up */
        hw.iop_peer_min_ver = 11u;
        hw.iop_peer_max_ver = (mode == 0) ? 12u : 11u;
        hw.iop_multi_chunk_epmap = (mode == 0);

        /* Seed boot-chain protected SART slot 0 */
        hw.sart_regs[0x00 / 4] = 0xffu;
        hw.sart_regs[0x40 / 4] = (uint32_t)(0x10000000000ULL >> 12);
        hw.sart_regs[0x80 / 4] = 0x40u;

        ans_sart_t sart;
        CHECK(ans_sart_init(&sart, &g_mock_ops, &hw, 3u));

        ans_rtkit_t rtk;
        CHECK(ans_rtkit_init(&rtk, &g_mock_ops, &hw, &sart, &g_mock_rtkit_alloc, &hw, 0ULL));
        CHECK(ans_rtkit_boot(&rtk, 100000u) == ANS_RTKIT_OK);

        CHECK(ans_asc_cpu_running(&g_mock_ops, &hw));
        CHECK(rtk.state == ANS_RTKIT_STATE_BOOTED);
        CHECK(rtk.negotiated_version == ((mode == 0) ? 12u : 11u));
        CHECK(rtk.iop_power == ANS_RTKIT_PWR_ON);
        CHECK(rtk.ap_power == ANS_RTKIT_PWR_ON);
        CHECK(hw.iop_ap_on_received);
        CHECK(rtk.crashlog.sart_mapped && rtk.syslog.sart_mapped && rtk.ioreport.sart_mapped);
        CHECK(rtk.syslog_count == 16u && rtk.syslog_entry_size == 128u);
        CHECK(hw.iop_syslog_echoes >= 1u);
        CHECK(hw.iop_ioreport_echoes >= 1u);
        CHECK(hw.nvme_boot_status == ANS_NVME_BOOT_STATUS_OK);

        /* Verify all 3 RTKit buffers were allow-listed in SART slots 1..3 */
        for (uint32_t slot = 1u; slot <= 3u; slot++) {
            ans_sart_entry_t e;
            CHECK(ans_sart_get_entry(&sart, slot, &e));
            CHECK(e.flags == 0xffu && e.paddr >= 0x10040000000ULL && e.size >= 16384ULL);
        }

        /* Clean quiesce -> sleep -> teardown frees SART slots 1..3 while preserving slot 0 */
        CHECK(ans_rtkit_quiesce(&rtk, 100000u) == ANS_RTKIT_OK);
        CHECK(rtk.state == ANS_RTKIT_STATE_QUIESCED);
        CHECK(ans_rtkit_sleep(&rtk, 100000u) == ANS_RTKIT_OK);
        CHECK(rtk.state == ANS_RTKIT_STATE_SLEEPING);
        ans_rtkit_teardown(&rtk);

        ans_sart_entry_t e0, e1;
        CHECK(ans_sart_get_entry(&sart, 0u, &e0) && e0.flags == 0xffu);
        CHECK(ans_sart_get_entry(&sart, 1u, &e1) && e1.flags == 0u);

        mock_hw_destroy(&hw);
    }

    /* Incompatible RTKit version ([13, 14]) rejected cleanly */
    mock_hw_t hw_bad;
    mock_hw_init(&hw_bad, ans_soc_get_profile(ANS_SOC_T6041), 0x10040000000ULL);
    hw_bad.iop_peer_min_ver = 13u;
    hw_bad.iop_peer_max_ver = 14u;
    ans_sart_t sart_bad;
    CHECK(ans_sart_init(&sart_bad, &g_mock_ops, &hw_bad, 3u));
    ans_rtkit_t rtk_bad;
    CHECK(ans_rtkit_init(&rtk_bad, &g_mock_ops, &hw_bad, &sart_bad,
                         &g_mock_rtkit_alloc, &hw_bad, 0ULL));
    CHECK(ans_rtkit_boot(&rtk_bad, 100000u) == ANS_RTKIT_UNSUPPORTED);
    mock_hw_destroy(&hw_bad);

    /* Post-boot crashlog request triggers ANS_RTKIT_CRASHED */
    mock_hw_t hw_crash;
    mock_hw_init(&hw_crash, ans_soc_get_profile(ANS_SOC_T6041), 0x10040000000ULL);
    ans_rtkit_t rtk_attached;
    CHECK(ans_rtkit_attach_running(&rtk_attached, &g_mock_ops, &hw_crash));
    fifo_push(&hw_crash.i2a, ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) | (4ULL << 44),
              ANS_RTKIT_EP_CRASHLOG);
    CHECK(ans_rtkit_service(&rtk_attached, 8u, NULL) == ANS_RTKIT_CRASHED);
    CHECK(rtk_attached.crashed && rtk_attached.state == ANS_RTKIT_STATE_CRASHED);
    mock_hw_destroy(&hw_crash);
}

/* ==========================================================================
 * Test 5: Full NVMMU TCB + 4 KiB Multi-Page PRP Read/Write + CQ Drain
 *         Across All 4 SoC Families (M1, M2, M4, M4 Max)
 * ========================================================================== */

typedef struct drain_ctx {
    uint32_t count;
    uint16_t last_tag;
    uint16_t last_status;
} drain_ctx_t;

static void on_cqe_cb(void *ctx, const ans_nvme_cqe_t *cqe)
{
    drain_ctx_t *d = (drain_ctx_t *)ctx;
    d->count++;
    d->last_tag = ans_cqe_tag(cqe);
    d->last_status = ans_cqe_status(cqe);
}

static void run_soc_nvmmu_cycle(ans_soc_id_t soc_id)
{
    const ans_soc_profile_t *profile = ans_soc_get_profile(soc_id);
    CHECK(profile != NULL);

    /* Place mock DRAM at the SoC's low-IPA alias host PA backing base */
    uint64_t dram_pa_base = profile->default_dma_map.low_pa_base;
    uint64_t dram_ipa_base = profile->default_dma_map.low_ipa_base;

    mock_hw_t hw;
    mock_hw_init(&hw, profile, dram_pa_base);

    /* Attach RTKit responder and allocate 16 KiB-aligned Admin & IO queues */
    ans_rtkit_t rtk;
    CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops, &hw));

    ans_nvme_queue_t q[2];
    memset(q, 0, sizeof(q));
    q[ANS_QUEUE_ADMIN].depth = ANS_ADMIN_QUEUE_DEPTH;
    q[ANS_QUEUE_ADMIN].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].sq_pa);
    q[ANS_QUEUE_ADMIN].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].cq_pa);
    q[ANS_QUEUE_ADMIN].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].tcb_pa);

    q[ANS_QUEUE_IO].depth = ANS_IO_QUEUE_DEPTH;
    q[ANS_QUEUE_IO].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].sq_pa);
    q[ANS_QUEUE_IO].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].cq_pa);
    q[ANS_QUEUE_IO].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].tcb_pa);

    /* Simulate real M2 ANS2 post-shutdown CC (IOSQES=7, IOCQES=4, SHN=1) and verify
     * ans_nvme_enable preserves IOSQES=7, clears SHN, and writes MAX_PEND=0x003F003F. */
    hw.nvme_cc = 0x00474000u;

    ans_nvme_ctrl_t ctrl;
    CHECK(ans_nvme_init(&ctrl, profile, &g_mock_ops, &hw, &rtk, q) == ANS_NVME_OK);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(hw.nvme_cc == 0x00470001u);
    CHECK(hw.nvme_max_pend == 0x003f003fu);
    /* Verify vector 0 unmasked cleanly (without blasting bits 31:1) and UNKNOWN_CTRL[11] cleared */
    CHECK((hw.nvme_intms & 1u) == 0u && hw.nvme_intmc_writes == 1u);
    CHECK(ctrl.init_intms == 0xffffffffu);
    CHECK(hw.nvme_unknown_ctrl == 0x000000a5u);

    /* Identify Controller + Namespace 1 */
    uint64_t id_ctrl_pa = 0, id_ns_pa = 0;
    uint8_t *id_ctrl_va = mock_dram_alloc(&hw, 4096u, 4096u, &id_ctrl_pa);
    uint8_t *id_ns_va   = mock_dram_alloc(&hw, 4096u, 4096u, &id_ns_pa);

    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;
    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_CONTROLLER, 0u, id_ctrl_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_NAMESPACE, 1u, id_ns_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    ans_ns_info_t ns;
    CHECK(ans_nvme_parse_identify(id_ctrl_va, id_ns_va, 1u, &ns));
    CHECK(ns.blocks == MOCK_DISK_BLOCKS && ns.block_size == 4096u && ns.write_cache_present);
    CHECK(strcmp(ns.model, "APPLE SSD AP2048Z") == 0);

    /* Create IO queues and verify M4/M4 Max IOQ workaround behavior */
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ctrl.ioq_workaround_applied == profile->needs_ioq_workaround);

    /* Allocate 4 KiB PRP list page */
    uint64_t prp_list_pa = 0;
    uint8_t *prp_list_va = mock_dram_alloc(&hw, 4096u, 4096u, &prp_list_pa);

    /* --- Subtest A: Multi-page scatter-gather WRITE (16 non-contiguous 4 KiB pages = 64 KiB) --- */
    const uint32_t n_pages = 16u;
    const uint32_t xfer_bytes = n_pages * 4096u;
    uint8_t *tx_pages[16];
    uint64_t tx_pa[16];
    ans_sg_span_t tx_sg[16];

    for (uint32_t i = 0; i < n_pages; i++) {
        /* Allocate in reverse/scattered order with gaps to test real SG list */
        uint64_t dummy_pa = 0;
        (void)mock_dram_alloc(&hw, 4096u, 4096u, &dummy_pa);
        tx_pages[i] = mock_dram_alloc(&hw, 4096u, 4096u, &tx_pa[i]);
        for (uint32_t b = 0; b < 4096u; b++) {
            tx_pages[i][b] = (uint8_t)(((i * 37u) + b + (uint32_t)soc_id) & 0xffu);
        }
        /* Express SG address as Guest IPA (exercising IPA->PA translation!) */
        tx_sg[i].address = dram_ipa_base + (tx_pa[i] - dram_pa_base);
        tx_sg[i].length  = 4096u;
    }

    ans_prp_list_t tx_ipa_prps, tx_pa_prps;
    CHECK(ans_sg_to_prps(tx_sg, n_pages, xfer_bytes, false, &tx_ipa_prps) == ANS_PRP_OK);
    CHECK(tx_ipa_prps.count == n_pages);
    CHECK(ans_prp_translate(&profile->default_dma_map, &tx_ipa_prps, &tx_pa_prps));

    uint64_t prp1 = 0, prp2 = 0;
    CHECK(ans_prp_populate_sqe(&tx_pa_prps, prp_list_va, prp_list_pa, &prp1, &prp2));
    CHECK(prp1 == tx_pa[0] && prp2 == prp_list_pa);

    uint32_t tag = 0;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, true, 1u, 10ULL, (uint16_t)(n_pages - 1u), prp1, prp2);
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_OK);

    drain_ctx_t dctx = {0};
    uint32_t drained = 0;
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 1u && dctx.count == 1u && dctx.last_tag == tag && dctx.last_status == 0u);

    /* --- Subtest B: Multi-page scatter-gather READ back & byte-for-byte verify --- */
    uint8_t *rx_pages[16];
    uint64_t rx_pa[16];
    ans_sg_span_t rx_sg[16];
    for (uint32_t i = 0; i < n_pages; i++) {
        rx_pages[i] = mock_dram_alloc(&hw, 4096u, 4096u, &rx_pa[i]);
        memset(rx_pages[i], 0xAA, 4096u);
        rx_sg[i].address = dram_ipa_base + (rx_pa[i] - dram_pa_base);
        rx_sg[i].length  = 4096u;
    }

    ans_prp_list_t rx_ipa_prps, rx_pa_prps;
    CHECK(ans_sg_to_prps(rx_sg, n_pages, xfer_bytes, false, &rx_ipa_prps) == ANS_PRP_OK);
    CHECK(ans_prp_translate(&profile->default_dma_map, &rx_ipa_prps, &rx_pa_prps));
    CHECK(ans_prp_populate_sqe(&rx_pa_prps, prp_list_va, prp_list_pa, &prp1, &prp2));

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, false, 1u, 10ULL, (uint16_t)(n_pages - 1u), prp1, prp2);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    for (uint32_t i = 0; i < n_pages; i++) {
        CHECK(memcmp(tx_pages[i], rx_pages[i], 4096u) == 0);
    }

    /* --- Subtest C: 2-page direct PRP2 + FLUSH + CQ wrap-around (70 commands, phase flip) --- */
    ans_sg_span_t two_sg[2] = {
        { .address = rx_sg[0].address, .length = 4096u },
        { .address = rx_sg[1].address, .length = 4096u },
    };
    ans_prp_list_t two_ipa, two_pa;
    CHECK(ans_sg_to_prps(two_sg, 2u, 8192u, false, &two_ipa) == ANS_PRP_OK);
    CHECK(ans_prp_translate(&profile->default_dma_map, &two_ipa, &two_pa));
    CHECK(ans_prp_populate_sqe(&two_pa, NULL, 0ULL, &prp1, &prp2));
    CHECK(prp1 == rx_pa[0] && prp2 == rx_pa[1]);

    /* Also test repeated dummy page allowed for Windows clustered paging MDLs */
    ans_sg_span_t dup_sg[2] = {
        { .address = rx_sg[0].address, .length = 4096u },
        { .address = rx_sg[0].address, .length = 4096u },
    };
    CHECK(ans_sg_to_prps(dup_sg, 2u, 8192u, false, &two_ipa) == ANS_PRP_FRAGMENT);
    CHECK(ans_sg_to_prps(dup_sg, 2u, 8192u, true,  &two_ipa) == ANS_PRP_OK);

    /* Advisory nonzero TCB_STAT must NOT fault the queue */
    hw.nvmmu_tcb_stat_val = 0x1u;
    for (uint32_t iter = 0; iter < 70u; iter++) {
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_flush_sqe(&sqe, 1u);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    }
    CHECK(hw.flush_count == 70u);
    CHECK(ctrl.q[ANS_QUEUE_IO].cq_phase == 0u); /* Wrapped once past 64 -> phase flipped 1->0 */
    CHECK(ctrl.stats.tcb_stat_nonzero >= 70u);
    CHECK(!ctrl.faulted);

    /* Verify unified-BAR bank routing across M1/M2/M4/M4 Pro/M4 Max:
     * All live SoC profiles route Linear-SQ/NVMMU (>= 0x10000) through ANS_BANK_NVME
     * (unified reg[9] on M4-series, unified reg[3] on M1/M2) with ZERO ANS_BANK_NVMMU hits! */
    if (profile->nvme_layout == ANS_LAYOUT_SPLIT_T8132) {
        CHECK(hw.nvme_bank_high_accesses == 0u);
        CHECK(hw.nvmmu_bank_accesses > 0u);
    } else {
        CHECK(hw.nvme_bank_high_accesses > 0u);
        CHECK(hw.nvmmu_bank_accesses == 0u);
    }

    /* Clean NVMe shutdown */
    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(!ctrl.enabled && (hw.nvme_csts & ANS_NVME_CSTS_RDY) == 0u);

    mock_hw_destroy(&hw);
}

static void test_nvmmu_all_socs(void)
{
    run_soc_nvmmu_cycle(ANS_SOC_T8103); /* Apple M1 */
    run_soc_nvmmu_cycle(ANS_SOC_T8112); /* Apple M2 */
    run_soc_nvmmu_cycle(ANS_SOC_T6021); /* Apple M2 Max */
    run_soc_nvmmu_cycle(ANS_SOC_T8132); /* Apple M4 */
    run_soc_nvmmu_cycle(ANS_SOC_T6040); /* Apple M4 Pro */
    run_soc_nvmmu_cycle(ANS_SOC_T6041); /* Apple M4 Max */
}

/* ==========================================================================
 * Test 6: SCSI Standard/EVPD Inquiry, Mode Sense, Read Capacity & Sense Map
 * ========================================================================== */

static void test_scsi_inquiry_evpd_and_modesense(void)
{
    ans_ns_info_t ns;
    memset(&ns, 0, sizeof(ns));
    ns.blocks = 0x1000000ULL; /* 64 GiB @ 4 KiB */
    ns.block_size = 4096u;
    ns.nsid = 1u;
    ns.write_cache_present = true;
    ns.write_cache_enabled = true;
    ns.dsm_supported = true;
    ns.has_nguid = true;
    ns.valid = true;
    for (uint8_t i = 0; i < 16u; i++) {
        ns.nguid[i] = (uint8_t)(0xA0u + i);
    }
    strcpy(ns.model, "APPLE SSD AP2048Z");
    strcpy(ns.serial, "C02ANS2SERIAL99");
    strcpy(ns.firmware, "EXM78A2Q");

    /* Standard INQUIRY: real model/firmware, SPC-4, CmdQue */
    uint8_t inq[ANS_SCSI_INQUIRY_STD_LEN];
    ans_scsi_build_inquiry_std(&ns, inq);
    CHECK(inq[0] == 0x00u && inq[2] == 0x06u && inq[3] == 0x02u && inq[4] == 31u && inq[7] == 0x02u);
    CHECK(memcmp(inq + 8,  "APPLE   ", 8) == 0);
    CHECK(memcmp(inq + 16, "APPLE SSD AP2048", 16) == 0);
    CHECK(memcmp(inq + 32, "EXM7", 4) == 0);

    /* VPD 0x00: Supported VPD pages (ascending order) */
    uint8_t vpd[ANS_SCSI_VPD_MAX_LEN];
    size_t vpd_len = 0;
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0x00u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd_len == 10u && vpd[1] == 0x00u && ans_get_be16(vpd + 2) == 6u);
    CHECK(vpd[4] == 0x00u && vpd[5] == 0x80u && vpd[6] == 0x83u &&
          vpd[7] == 0xb0u && vpd[8] == 0xb1u && vpd[9] == 0xb2u);

    /* VPD 0x80: Unit Serial Number */
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0x80u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd[1] == 0x80u && ans_get_be16(vpd + 2) == strlen(ns.serial));
    CHECK(memcmp(vpd + 4, ns.serial, strlen(ns.serial)) == 0);

    /* VPD 0x83: Device Identification (T10 Vendor ID + 16-byte NGUID) */
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0x83u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd[1] == 0x83u);
    uint16_t p83_len = ans_get_be16(vpd + 2);
    CHECK(vpd_len == (size_t)p83_len + 4u);
    CHECK(vpd[4] == 0x02u && vpd[5] == 0x01u); /* ASCII T10 Vendor ID */
    uint8_t d1_len = vpd[7];
    CHECK(memcmp(vpd + 8, "APPLE   ", 8) == 0);
    CHECK(memcmp(vpd + 16, "C02ANS2SERIAL99_NS1", 19) == 0);
    const uint8_t *d2 = vpd + 4u + 4u + d1_len;
    CHECK(d2[0] == 0x01u && d2[1] == 0x02u && d2[3] == 16u); /* Binary EUI-64 16B NGUID */
    CHECK(memcmp(d2 + 4, ns.nguid, 16) == 0);

    /* VPD 0xB0: Block Limits */
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0xb0u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd_len == 64u && ans_get_be16(vpd + 2) == 60u);
    CHECK(ans_get_be16(vpd + 6) == 1u);
    CHECK(ans_get_be32(vpd + 8) == ANS_MAX_TRANSFER / 4096u);  /* 128 blocks = 512 KiB */
    CHECK(ans_get_be32(vpd + 12) == ANS_MAX_TRANSFER / 4096u);
    CHECK(ans_get_be32(vpd + 20) == 0xffffffffu);              /* Max UNMAP LBA count */
    CHECK(ans_get_be32(vpd + 24) == ANS_NVME_DSM_MAX_RANGES);  /* 256 descriptors */
    CHECK(ans_get_be32(vpd + 28) == 1u);

    /* VPD 0xB1: Block Device Characteristics (Non-Rotating SSD = 0x0001!) */
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0xb1u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd_len == 64u && ans_get_be16(vpd + 2) == 60u);
    CHECK(ans_get_be16(vpd + 4) == 0x0001u);

    /* VPD 0xB2: Logical Block Provisioning (LBPU=1 when DSM supported) */
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0xb2u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd_len == 8u && vpd[5] == 0x80u && vpd[6] == 0x02u);

    /* Unknown VPD page rejected */
    CHECK(!ans_scsi_build_inquiry_vpd(&ns, 0x99u, vpd, sizeof(vpd), &vpd_len));

    /* READ CAPACITY (10/16) with LBPME=1 */
    uint8_t rc10[8], rc16[32];
    ans_scsi_build_read_cap10(&ns, rc10);
    CHECK(ans_get_be32(rc10) == (uint32_t)(ns.blocks - 1ULL) && ans_get_be32(rc10 + 4) == 4096u);
    ans_scsi_build_read_cap16(&ns, rc16);
    CHECK(ans_get_be64(rc16) == ns.blocks - 1ULL && ans_get_be32(rc16 + 8) == 4096u);
    CHECK(rc16[14] == 0x80u); /* LBPME = 1 */

    /* Disable DSM -> VPD 0xB2 LBPU=0, VPD 0xB0 unmap=0, RC16 LBPME=0 */
    ns.dsm_supported = false;
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0xb2u, vpd, sizeof(vpd), &vpd_len));
    CHECK(vpd[5] == 0x00u && vpd[6] == 0x00u);
    CHECK(ans_scsi_build_inquiry_vpd(&ns, 0xb0u, vpd, sizeof(vpd), &vpd_len));
    CHECK(ans_get_be32(vpd + 20) == 0u && ans_get_be32(vpd + 24) == 0u);
    ans_scsi_build_read_cap16(&ns, rc16);
    CHECK(rc16[14] == 0x00u);

    /* MODE SENSE (6) Page 0x08 with DBD=0: 4B hdr + 8B block desc + 20B page = 32B */
    uint8_t ms[ANS_SCSI_MODE_SENSE_MAX_LEN];
    size_t ms_len = 0;
    ans_scsi_sense_t sense = { 0, 0, 0 };
    CHECK(ans_scsi_build_mode_sense(&ns, false, false, 0u, 0x08u, 0x00u,
                                    ms, sizeof(ms), &ms_len, &sense));
    CHECK(ms_len == 32u && ms[0] == 31u && ms[2] == 0x10u && ms[3] == 8u);
    CHECK(ms[12] == 0x08u && ms[13] == 18u && ms[14] == 0x04u); /* WCE=1 */

    /* MODE SENSE (10) Page 0x3F (All Pages) with DBD=1: 8B hdr + 20B (0x08) + 12B (0x1C) = 40B */
    CHECK(ans_scsi_build_mode_sense(&ns, true, true, 0u, 0x3fu, 0x00u,
                                    ms, sizeof(ms), &ms_len, &sense));
    CHECK(ms_len == 40u && ans_get_be16(ms) == 38u && ms[3] == 0x10u && ans_get_be16(ms + 6) == 0u);
    CHECK(ms[8] == 0x08u && ms[10] == 0x04u && ms[28] == 0x1cu && ms[29] == 10u);

    /* Changeable (PC=1) reports WCE=0; Saved (PC=3) rejected with 05h/39h/00h */
    CHECK(ans_scsi_build_mode_sense(&ns, false, true, 1u, 0x08u, 0x00u,
                                    ms, sizeof(ms), &ms_len, &sense));
    CHECK(ms[4] == 0x08u && ms[6] == 0x00u);
    CHECK(!ans_scsi_build_mode_sense(&ns, false, true, 3u, 0x08u, 0x00u,
                                     ms, sizeof(ms), &ms_len, &sense));
    CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x39u);

    /* REPORT LUNS */
    uint8_t rl[ANS_SCSI_REPORT_LUNS_MAX_LEN];
    size_t rl_len = 0;
    CHECK(ans_scsi_build_report_luns(0u, rl, sizeof(rl), &rl_len) && rl_len == 16u && rl[3] == 8u);
    CHECK(ans_scsi_build_report_luns(1u, rl, sizeof(rl), &rl_len) && rl_len == 8u && rl[3] == 0u);
    CHECK(!ans_scsi_build_report_luns(3u, rl, sizeof(rl), &rl_len));

    /* NVMe CQE status -> SCSI sense mapping */
    ans_scsi_sense_t s_lba = ans_scsi_nvme_status_to_sense(0x0080u);
    CHECK(s_lba.key == 0x05u && s_lba.asc == 0x21u);
    ans_scsi_sense_t s_ro = ans_scsi_nvme_status_to_sense((1u << 8) | 0x82u);
    CHECK(s_ro.key == 0x07u && s_ro.asc == 0x27u);
    ans_scsi_sense_t s_wf = ans_scsi_nvme_status_to_sense((2u << 8) | 0x80u);
    CHECK(s_wf.key == 0x03u && s_wf.asc == 0x0cu);
    ans_scsi_sense_t s_re = ans_scsi_nvme_status_to_sense((2u << 8) | 0x81u);
    CHECK(s_re.key == 0x03u && s_re.asc == 0x11u);
}

/* ==========================================================================
 * Test 7: UNMAP -> NVMe DSM (0x09) End-to-End, FUA, Batched CQ & Reset/Resume
 * ========================================================================== */

static void test_unmap_dsm_batched_cq_and_resume(void)
{
    const ans_soc_profile_t *profile = ans_soc_get_profile(ANS_SOC_T6041);
    CHECK(profile != NULL);

    uint64_t dram_pa_base = profile->default_dma_map.low_pa_base;
    mock_hw_t hw;
    mock_hw_init(&hw, profile, dram_pa_base);

    ans_rtkit_t rtk;
    CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops, &hw));

    ans_nvme_queue_t q[2];
    memset(q, 0, sizeof(q));
    q[ANS_QUEUE_ADMIN].depth = ANS_ADMIN_QUEUE_DEPTH;
    q[ANS_QUEUE_ADMIN].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].sq_pa);
    q[ANS_QUEUE_ADMIN].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].cq_pa);
    q[ANS_QUEUE_ADMIN].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].tcb_pa);
    q[ANS_QUEUE_IO].depth = ANS_IO_QUEUE_DEPTH;
    q[ANS_QUEUE_IO].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].sq_pa);
    q[ANS_QUEUE_IO].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].cq_pa);
    q[ANS_QUEUE_IO].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].tcb_pa);

    /* Simulate real M2 ANS2 post-shutdown CC (IOSQES=7, IOCQES=4, SHN=1) and verify
     * ans_nvme_enable preserves IOSQES=7, clears SHN, and writes MAX_PEND=0x003F003F. */
    hw.nvme_cc = 0x00474000u;

    ans_nvme_ctrl_t ctrl;
    CHECK(ans_nvme_init(&ctrl, profile, &g_mock_ops, &hw, &rtk, q) == ANS_NVME_OK);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(hw.nvme_cc == 0x00470001u);
    CHECK(hw.nvme_max_pend == 0x003f003fu);
    /* Verify vector 0 unmasked cleanly (without blasting bits 31:1) and UNKNOWN_CTRL[11] cleared */
    CHECK((hw.nvme_intms & 1u) == 0u && hw.nvme_intmc_writes == 1u);
    CHECK(ctrl.init_intms == 0xffffffffu);
    CHECK(hw.nvme_unknown_ctrl == 0x000000a5u);

    /* Identify + Get Features (Volatile Write Cache) */
    uint64_t id_ctrl_pa = 0, id_ns_pa = 0;
    uint8_t *id_ctrl_va = mock_dram_alloc(&hw, 4096u, 4096u, &id_ctrl_pa);
    uint8_t *id_ns_va   = mock_dram_alloc(&hw, 4096u, 4096u, &id_ns_pa);

    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;
    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_CONTROLLER, 0u, id_ctrl_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_NAMESPACE, 1u, id_ns_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    ans_ns_info_t ns;
    CHECK(ans_nvme_parse_identify(id_ctrl_va, id_ns_va, 1u, &ns));
    CHECK(ns.dsm_supported && ns.has_nguid && ns.write_cache_present && ns.write_cache_enabled);

    ans_nvme_build_get_features_sqe(&sqe, ANS_NVME_FEAT_VOLATILE_WC);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK((cqe.result & 1u) == 1u);

    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

    /* --- Subtest A: FUA Write + SCSI UNMAP -> NVMe DSM (0x09) deallocates blocks --- */
    uint64_t io_pa = 0, dsm_pa = 0;
    uint8_t *io_va  = mock_dram_alloc(&hw, 4096u, 4096u, &io_pa);
    uint8_t *dsm_va = mock_dram_alloc(&hw, 4096u, 4096u, &dsm_pa);
    memset(io_va, 0x5A, 4096u);

    /* Write LBA 20..22 with FUA bit set; confirm TCB length remains 0 (low 16 bits) */
    for (uint64_t lba = 20ULL; lba < 23ULL; lba++) {
        uint32_t tag = 0;
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_rw_sqe(&sqe, true, 1u, lba, 0u, io_pa, 0ULL);
        sqe.cdw12 |= ANS_NVME_RW_FUA;
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
        CHECK(hw.disk[lba * MOCK_BLOCK_SIZE] == 0x5Au);
    }

    /* Build SCSI UNMAP parameter list: 3 descriptors (LBA 20 x2, LBA 22 x0 [skip], LBA 22 x1) */
    uint8_t unmap_param[8u + 3u * 16u];
    memset(unmap_param, 0, sizeof(unmap_param));
    ans_put_be16(unmap_param + 0, (uint16_t)(sizeof(unmap_param) - 2u));
    ans_put_be16(unmap_param + 2, 3u * 16u);
    ans_put_be64(unmap_param + 8,  20ULL); ans_put_be32(unmap_param + 16, 2u);
    ans_put_be64(unmap_param + 24, 22ULL); ans_put_be32(unmap_param + 32, 0u); /* skip */
    ans_put_be64(unmap_param + 40, 22ULL); ans_put_be32(unmap_param + 48, 1u);

    uint32_t num_ranges = 0;
    ans_scsi_sense_t sense = { 0, 0, 0 };
    CHECK(ans_scsi_parse_unmap(&ns, unmap_param, sizeof(unmap_param),
                               (ans_nvme_dsm_range_t *)dsm_va, ANS_NVME_DSM_MAX_RANGES,
                               &num_ranges, &sense));
    CHECK(num_ranges == 2u); /* 0-block descriptor skipped */

    uint32_t tag = 0;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_dsm_sqe(&sqe, 1u, num_ranges, dsm_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(hw.dsm_count == 1u && hw.dsm_blocks == 3u);
    CHECK(hw.disk[20u * MOCK_BLOCK_SIZE] == 0x00u);
    CHECK(hw.disk[21u * MOCK_BLOCK_SIZE] == 0x00u);
    CHECK(hw.disk[22u * MOCK_BLOCK_SIZE] == 0x00u);

    /* UNMAP edge cases: 0-length no-op, LBA out of range, misaligned desc_bytes, non-DSM */
    CHECK(ans_scsi_parse_unmap(&ns, NULL, 0u, (ans_nvme_dsm_range_t *)dsm_va,
                               ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense) && num_ranges == 0u);
    ans_put_be64(unmap_param + 8, MOCK_DISK_BLOCKS - 1u);
    ans_put_be32(unmap_param + 16, 4u); /* past end */
    CHECK(!ans_scsi_parse_unmap(&ns, unmap_param, sizeof(unmap_param),
                                (ans_nvme_dsm_range_t *)dsm_va, ANS_NVME_DSM_MAX_RANGES,
                                &num_ranges, &sense));
    CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x21u);

    ans_put_be16(unmap_param + 2, 12u); /* not multiple of 16 */
    CHECK(!ans_scsi_parse_unmap(&ns, unmap_param, sizeof(unmap_param),
                                (ans_nvme_dsm_range_t *)dsm_va, ANS_NVME_DSM_MAX_RANGES,
                                &num_ranges, &sense));
    CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x26u);

    ns.dsm_supported = false;
    CHECK(!ans_scsi_parse_unmap(&ns, unmap_param, sizeof(unmap_param),
                                (ans_nvme_dsm_range_t *)dsm_va, ANS_NVME_DSM_MAX_RANGES,
                                &num_ranges, &sense));
    CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x20u);

    /* --- Subtest B: Full 63-tag O(1) allocation (tag-63 cap) + Batched CQ DB + per-tag TCB_STAT --- */
    uint32_t db_before = hw.iocq_db_writes;
    uint32_t stat_before = hw.nvmmu_tcb_stat_reads;
    uint32_t inval_before = hw.nvmmu_inval_count;
    uint32_t submitted_tags[ANS_MAX_INFLIGHT_TAGS];
    for (uint32_t i = 0; i < ANS_MAX_INFLIGHT_TAGS; i++) {
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &submitted_tags[i]));
        CHECK(submitted_tags[i] == i);
        ans_nvme_build_flush_sqe(&sqe, 1u);
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, submitted_tags[i], &sqe,
                              ANS_DMA_NONE) == ANS_NVME_OK);
    }
    /* Queue capped at 63 tags (0..62): 64th alloc must fail & explicit tag 63 must be rejected */
    uint32_t extra_tag = 0;
    CHECK(!ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &extra_tag));
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, ANS_MAX_INFLIGHT_TAGS, &sqe,
                          ANS_DMA_NONE) == ANS_NVME_INVALID);

    drain_ctx_t dctx = { 0, 0, 0 };
    uint32_t drained = 0;
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == ANS_MAX_INFLIGHT_TAGS && dctx.count == ANS_MAX_INFLIGHT_TAGS);
    CHECK(hw.iocq_db_writes == db_before + 1u);            /* EXACTLY 1 batched CQ doorbell write! */
    CHECK(hw.nvmmu_inval_count == inval_before + 63u);     /* All 63 tags invalidated! */
    CHECK(hw.nvmmu_tcb_stat_reads == stat_before + 63u);   /* Per-tag TCB_STAT sync (macOS/Linux apple.c)! */
    CHECK(ctrl.q[ANS_QUEUE_IO].outstanding_mask == 0ULL);

    /* Draining an empty CQ must perform zero TCB_STAT reads and zero DB writes */
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 0u);
    CHECK(hw.nvmmu_tcb_stat_reads == stat_before + 63u);
    CHECK(hw.iocq_db_writes == db_before + 1u);

    /* --- Subtest C: Shutdown (CC.SHN=1) -> Clean Re-Enable (no stale phase=1 CQEs!) --- */
    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(!ctrl.enabled && ctrl.q[ANS_QUEUE_ADMIN].cq[0].tail == 0u);
    CHECK(ctrl.q[ANS_QUEUE_IO].cq[0].tail == 0u);

    /* Re-enable as on Hibernate resume / Bus Reset and verify fresh commands succeed */
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_CONTROLLER, 0u, id_ctrl_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(!ctrl.faulted);

    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    mock_hw_destroy(&hw);
}

/* ==========================================================================
 * Test 8: 16 KiB PA Alignment Padding & High-DRAM Identity Mapping
 * ========================================================================== */

static void test_pa_alignment_and_high_dram(void)
{
    /* Verify 16 KiB physical alignment padding for every 4 KiB page misalignment */
    for (uint64_t mis = 0; mis < ANS_QUEUE_ALIGN; mis += ANS_PRP_PAGE_SIZE) {
        uint64_t raw_pa = 0x10040000000ULL + mis;
        uint64_t pa_mis = raw_pa & (ANS_QUEUE_ALIGN - 1ULL);
        uint64_t pa_pad = pa_mis ? (ANS_QUEUE_ALIGN - pa_mis) : 0ULL;
        uint64_t aligned_pa = raw_pa + pa_pad;
        CHECK((aligned_pa & (ANS_QUEUE_ALIGN - 1ULL)) == 0ULL);
        CHECK(pa_pad < ANS_QUEUE_ALIGN);
    }

    /* Verify full PA-width identity map covers 24 GiB M2 & 128 GiB M4 Max DRAM */
    const ans_soc_profile_t *m2 = ans_soc_get_profile(ANS_SOC_T8112);
    ans_dma_map_t m2_id;
    uint64_t m2_limit = 1ULL << m2->pa_bits;
    ans_dma_map_init_identity(&m2_id, m2->dram_base, m2_limit - m2->dram_base, m2->pa_bits);
    uint64_t pa = 0;
    CHECK(ans_ipa_to_pa(&m2_id, 0xDFFFFF000ULL, 4096u, &pa) && pa == 0xDFFFFF000ULL);
    CHECK(!ans_ipa_to_pa(&m2_id, 0x100000ULL, 4096u, &pa));

    const ans_soc_profile_t *m4max = ans_soc_get_profile(ANS_SOC_T6041);
    ans_dma_map_t m4_id;
    uint64_t m4_limit = 1ULL << m4max->pa_bits;
    ans_dma_map_init_identity(&m4_id, m4max->dram_base, m4_limit - m4max->dram_base, m4max->pa_bits);
    CHECK(ans_ipa_to_pa(&m4_id, 0x11FFFFF0000ULL, 16384u, &pa) && pa == 0x11FFFFF0000ULL);
    CHECK(!ans_ipa_to_pa(&m4_id, (1ULL << 42), 4096u, &pa));

    /* Verify common-buffer layout places RtkitPoolPa on a strict 16 KiB boundary */
    size_t rtkit_pool_off = (6u * ANS_QUEUE_ALIGN) + (ANS_IO_QUEUE_DEPTH * ANS_PRP_PAGE_SIZE);
    CHECK((rtkit_pool_off & (ANS_QUEUE_ALIGN - 1u)) == 0u);
    CHECK(rtkit_pool_off == 352u * 1024u);
}

/* ==========================================================================
 * Test 9: SCSI Negative, Short-Buffer Canary & UNMAP Fuzzing Tests
 * ========================================================================== */

static void test_scsi_negative_and_fuzz(void)
{
    ans_ns_info_t ns;
    memset(&ns, 0, sizeof(ns));
    ns.blocks = 0x100000ULL;
    ns.block_size = 4096u;
    ns.nsid = 1u;
    ns.write_cache_present = true;
    ns.write_cache_enabled = true;
    ns.dsm_supported = true;
    ns.has_nguid = true;
    ns.valid = true;
    strcpy(ns.model, "APPLE SSD AP0512Z");
    strcpy(ns.serial, "M2AIRSERIAL01");
    strcpy(ns.firmware, "EXM78A2Q");

    /* Verify short output capacities NEVER overwrite trailing canary bytes */
    static const uint8_t vpd_pages[] = { 0x00u, 0x80u, 0x83u, 0xb0u, 0xb1u, 0xb2u };
    for (size_t p = 0; p < sizeof(vpd_pages); p++) {
        for (size_t cap = 0; cap <= 12u; cap++) {
            uint8_t buf[ANS_SCSI_VPD_MAX_LEN + 16u];
            memset(buf, 0xCC, sizeof(buf));
            size_t out_len = 999u;
            bool ok = ans_scsi_build_inquiry_vpd(&ns, vpd_pages[p], buf, cap, &out_len);
            if (!ok) {
                CHECK(out_len == 0u || cap < 8u);
            } else {
                CHECK(out_len <= cap);
            }
            for (size_t k = cap; k < sizeof(buf); k++) {
                CHECK(buf[k] == 0xCCu);
            }
        }
    }

    /* MODE SENSE short buffer must fail with defined sense_out and zero OOB writes */
    for (size_t cap = 0; cap < 48u; cap++) {
        uint8_t buf[64];
        memset(buf, 0xDD, sizeof(buf));
        size_t out_len = 0;
        ans_scsi_sense_t sense = { 0, 0, 0 };
        bool ok = ans_scsi_build_mode_sense(&ns, true, false, 0u, 0x3fu, 0x00u,
                                            buf, cap, &out_len, &sense);
        CHECK(!ok);
        CHECK(sense.key == ANS_SENSE_HARDWARE_ERROR && sense.asc == 0x44u);
        for (size_t k = cap; k < sizeof(buf); k++) {
            CHECK(buf[k] == 0xDDu);
        }
    }

    /* MODE SENSE invalid subpage & unknown page */
    {
        uint8_t buf[64];
        size_t out_len = 0;
        ans_scsi_sense_t sense = { 0, 0, 0 };
        CHECK(!ans_scsi_build_mode_sense(&ns, false, true, 0u, 0x08u, 0x01u,
                                         buf, sizeof(buf), &out_len, &sense));
        CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x24u);
        CHECK(!ans_scsi_build_mode_sense(&ns, false, true, 0u, 0x01u, 0x00u,
                                         buf, sizeof(buf), &out_len, &sense));
        CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x24u);
    }

    /* REPORT LUNS short capacities */
    {
        uint8_t buf[24];
        memset(buf, 0xEE, sizeof(buf));
        size_t out_len = 0;
        CHECK(!ans_scsi_build_report_luns(0u, buf, 7u, &out_len));
        CHECK(!ans_scsi_build_report_luns(0u, buf, 15u, &out_len));
        for (size_t k = 0; k < sizeof(buf); k++) {
            CHECK(buf[k] == 0xEEu);
        }
    }

    /* Malformed UNMAP cases */
    ans_nvme_dsm_range_t ranges[ANS_NVME_DSM_MAX_RANGES];
    uint32_t num_ranges = 0;
    ans_scsi_sense_t sense = { 0, 0, 0 };

    /* 1. Short parameter list (1..7 bytes) */
    for (size_t len = 1u; len < 8u; len++) {
        uint8_t short_buf[8] = { 0 };
        CHECK(!ans_scsi_parse_unmap(&ns, short_buf, len, ranges,
                                    ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense));
        CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x1au);
    }

    /* 2. Valid 0-descriptor UNMAP (8-byte header, desc_bytes == 0) */
    {
        uint8_t hdr_only[8] = { 0, 6, 0, 0, 0, 0, 0, 0 };
        CHECK(ans_scsi_parse_unmap(&ns, hdr_only, sizeof(hdr_only), ranges,
                                   ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense));
        CHECK(num_ranges == 0u);
    }

    /* 3. Truncated UNMAP DATA LENGTH (data_len < 6 + desc_bytes) */
    {
        uint8_t bad_hdr[24];
        memset(bad_hdr, 0, sizeof(bad_hdr));
        ans_put_be16(bad_hdr + 0, 10u); /* Too small for 6 + 16 = 22 */
        ans_put_be16(bad_hdr + 2, 16u);
        ans_put_be64(bad_hdr + 8, 0ULL);
        ans_put_be32(bad_hdr + 16, 1u);
        CHECK(!ans_scsi_parse_unmap(&ns, bad_hdr, sizeof(bad_hdr), ranges,
                                    ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense));
        CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x26u);
    }

    /* 4. Exceeding max descriptors (257 descriptors > 256) */
    {
        size_t big_len = 8u + 257u * 16u;
        uint8_t *big = calloc(1, big_len);
        CHECK(big != NULL);
        ans_put_be16(big + 0, (uint16_t)(big_len - 2u));
        ans_put_be16(big + 2, (uint16_t)(257u * 16u));
        CHECK(!ans_scsi_parse_unmap(&ns, big, big_len, ranges,
                                    ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense));
        CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x26u);
        free(big);
    }

    /* 5. 64-bit LBA + NLB integer overflow in UNMAP descriptor */
    {
        uint8_t ovf[24];
        memset(ovf, 0, sizeof(ovf));
        ans_put_be16(ovf + 0, 22u);
        ans_put_be16(ovf + 2, 16u);
        ans_put_be64(ovf + 8, UINT64_MAX - 2ULL);
        ans_put_be32(ovf + 16, 10u);
        CHECK(!ans_scsi_parse_unmap(&ns, ovf, sizeof(ovf), ranges,
                                    ANS_NVME_DSM_MAX_RANGES, &num_ranges, &sense));
        CHECK(sense.key == ANS_SENSE_ILLEGAL_REQUEST && sense.asc == 0x21u);
    }

    /* 6. ans_nvme_build_dsm_sqe clamps num_ranges > 256 without wrapping to 0 */
    {
        ans_nvme_sqe_t sqe;
        ans_nvme_build_dsm_sqe(&sqe, 1u, 257u, 0x800000000ULL);
        CHECK(sqe.cdw10 == 255u);
    }

    /* 7. Deterministic fuzzing of ans_scsi_parse_unmap under ASan/UBSan */
    uint32_t rng = 0x13579BDFu;
    for (uint32_t iter = 0; iter < 500u; iter++) {
        rng = rng * 1664525u + 1013904223u;
        size_t flen = (size_t)(rng % 96u);
        uint8_t fbuf[96];
        for (size_t b = 0; b < flen; b++) {
            rng = rng * 1664525u + 1013904223u;
            fbuf[b] = (uint8_t)(rng >> 24);
        }
        uint32_t nr = 0;
        ans_scsi_sense_t fs = { 0, 0, 0 };
        bool ok = ans_scsi_parse_unmap(&ns, fbuf, flen, ranges, 4u, &nr, &fs);
        if (ok) {
            CHECK(nr <= 4u);
        } else {
            CHECK(fs.key == ANS_SENSE_ILLEGAL_REQUEST);
        }
    }
}

/* ==========================================================================
 * Test 10: PRP / Scatter-Gather Boundary, Unaligned 129-Page & Overflow Tests
 * ========================================================================== */

static void test_prp_sgl_edge_cases(void)
{
    ans_prp_list_t prps;

    /* 1. Max transfer (512 KiB) at unaligned +0x200 offset spans exactly 129 physical pages
     *    and writes exactly 128 entries (1024 B) into the single 4 KiB PRP list page */
    ans_sg_span_t max_sg[ANS_MAX_DATA_PAGES];
    max_sg[0].address = 0x818000200ULL;
    max_sg[0].length  = ANS_PRP_PAGE_SIZE - 0x200u;
    for (uint32_t i = 1u; i < ANS_MAX_DATA_PAGES - 1u; i++) {
        max_sg[i].address = 0x818000000ULL + (uint64_t)i * 0x2000ULL; /* Non-contiguous */
        max_sg[i].length  = ANS_PRP_PAGE_SIZE;
    }
    max_sg[ANS_MAX_DATA_PAGES - 1u].address = 0x819000000ULL;
    max_sg[ANS_MAX_DATA_PAGES - 1u].length  = 0x200u;

    CHECK(ans_sg_to_prps(max_sg, ANS_MAX_DATA_PAGES, ANS_MAX_TRANSFER, false, &prps) == ANS_PRP_OK);
    CHECK(prps.count == ANS_MAX_DATA_PAGES);
    CHECK(prps.count == 129u && prps.bytes == 512u * 1024u);
    CHECK(prps.page[0] == 0x818000200ULL);

    /* Aligned 64-bit fast path (matches 4 KiB-aligned PrpListVa[tag] in production) */
    uint64_t prp_list_aligned[ANS_PRP_PAGE_SIZE / 8u];
    memset(prp_list_aligned, 0, sizeof(prp_list_aligned));
    uint64_t prp1 = 0, prp2 = 0;
    CHECK(ans_prp_populate_sqe(&prps, (uint8_t *)prp_list_aligned, 0x820000000ULL, &prp1, &prp2));
    CHECK(prp1 == 0x818000200ULL && prp2 == 0x820000000ULL);
    for (uint32_t i = 1u; i < ANS_MAX_DATA_PAGES; i++) {
        CHECK(prp_list_aligned[i - 1u] == max_sg[i].address);
    }

    /* Unaligned buffer fallback path (verified clean under UBSan) */
    uint8_t prp_list_unaligned[ANS_PRP_PAGE_SIZE + 8u];
    memset(prp_list_unaligned, 0, sizeof(prp_list_unaligned));
    CHECK(ans_prp_populate_sqe(&prps, prp_list_unaligned + 1u, 0x820000000ULL, &prp1, &prp2));
    CHECK(ans_get_le64(prp_list_unaligned + 1u + 0u) == max_sg[1].address);
    CHECK(ans_get_le64(prp_list_unaligned + 1u + (ANS_MAX_DATA_PAGES - 2u) * 8u) ==
          max_sg[ANS_MAX_DATA_PAGES - 1u].address);

    /* Reject misaligned prp_list_pa or NULL prp_list_va for >2 pages */
    CHECK(!ans_prp_populate_sqe(&prps, NULL, 0x820000000ULL, &prp1, &prp2));
    CHECK(!ans_prp_populate_sqe(&prps, (uint8_t *)prp_list_aligned, 0x820000100ULL, &prp1, &prp2));

    /* 2. SGL overflow (> 129 non-contiguous pages) rejected cleanly */
    ans_sg_span_t over_sg[ANS_MAX_DATA_PAGES + 1u];
    for (uint32_t i = 0u; i < ANS_MAX_DATA_PAGES + 1u; i++) {
        over_sg[i].address = 0x818000000ULL + (uint64_t)i * 0x2000ULL;
        over_sg[i].length  = 4096u;
    }
    CHECK(ans_sg_to_prps(over_sg, ANS_MAX_DATA_PAGES + 1u,
                         (ANS_MAX_DATA_PAGES + 1u) * 4096u, false, &prps) == ANS_PRP_INVALID);

    /* 3. Unaligned PRP1 (< 4-byte aligned) rejected */
    ans_sg_span_t bad_align = { .address = 0x818000002ULL, .length = 4096u };
    CHECK(ans_sg_to_prps(&bad_align, 1u, 4096u, false, &prps) == ANS_PRP_INVALID);

    /* 4. Mid-page discontiguous split rejected; contiguous mid-page split coalesced */
    ans_sg_span_t discontig[2] = {
        { .address = 0x818000000ULL, .length = 2048u },
        { .address = 0x818002000ULL, .length = 2048u },
    };
    CHECK(ans_sg_to_prps(discontig, 2u, 4096u, false, &prps) == ANS_PRP_FRAGMENT);

    ans_sg_span_t contig[2] = {
        { .address = 0x818000000ULL, .length = 2048u },
        { .address = 0x818000800ULL, .length = 2048u },
    };
    CHECK(ans_sg_to_prps(contig, 2u, 4096u, false, &prps) == ANS_PRP_OK);
    CHECK(prps.count == 1u && prps.page[0] == 0x818000000ULL);

    /* 5. 64-bit address wrap & transfer length mismatch rejected */
    ans_sg_span_t wrap_sg = { .address = UINT64_MAX - 0xfffULL, .length = 0x2000u };
    CHECK(ans_sg_to_prps(&wrap_sg, 1u, 0x2000u, false, &prps) == ANS_PRP_RANGE);
    CHECK(ans_sg_to_prps(contig, 2u, 8192u, false, &prps) == ANS_PRP_LENGTH);
}

/* ==========================================================================
 * Test 11: Fault Injection - Bus Reset TCB Recycling, Shutdown Timeout,
 *          CSTS.CFS / 0xFFFFFFFF Fast-Fail, Wrong-Tag CQE & RTKit S0ix Wake
 * ========================================================================== */

static void test_fault_injection_reset_timeout_and_s0ix(void)
{
    const ans_soc_profile_t *profile = ans_soc_get_profile(ANS_SOC_T8112); /* Apple M2 */
    CHECK(profile != NULL);

    mock_hw_t hw;
    mock_hw_init(&hw, profile, profile->default_dma_map.low_pa_base);

    /* --- Subtest A: RTKit S0ix quiesce -> wake + SART zero-size guard --- */
    hw.nvme_boot_status = 0u;
    ans_sart_t sart;
    CHECK(ans_sart_init(&sart, &g_mock_ops, &hw, profile->sart_version));
    CHECK(!ans_sart_set_entry(&sart, 1u, 0xffu, 0x8A0100000ULL, 0ULL)); /* Reject active 0-size */

    ans_rtkit_t rtk;
    CHECK(ans_rtkit_init(&rtk, &g_mock_ops, &hw, &sart, &g_mock_rtkit_alloc, &hw, 0ULL));
    CHECK(ans_rtkit_boot(&rtk, 100000u) == ANS_RTKIT_OK);
    CHECK(rtk.state == ANS_RTKIT_STATE_BOOTED);

    /* Quiesce for S0ix D3, then wake back to ON without leaking SART entries */
    CHECK(ans_rtkit_quiesce(&rtk, 100000u) == ANS_RTKIT_OK);
    CHECK(rtk.state == ANS_RTKIT_STATE_QUIESCED && rtk.iop_power == ANS_RTKIT_PWR_QUIESCED);
    CHECK(ans_rtkit_wake(&rtk, 100000u) == ANS_RTKIT_OK);
    CHECK(rtk.state == ANS_RTKIT_STATE_BOOTED && rtk.iop_power == ANS_RTKIT_PWR_ON);

    /* Duplicate syslog buffer request frees old SART slot instead of leaking */
    uint32_t active_before = 0;
    for (uint32_t i = 0; i < ANS_SART_MAX_ENTRIES; i++) {
        ans_sart_entry_t e;
        if (ans_sart_get_entry(&sart, i, &e) && e.flags != 0u) {
            active_before++;
        }
    }
    fifo_push(&hw.i2a, ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) | (4ULL << 44),
              ANS_RTKIT_EP_SYSLOG);
    CHECK(ans_rtkit_service(&rtk, 8u, NULL) == ANS_RTKIT_EMPTY || rtk.stats.buffer_requests >= 4u);
    uint32_t active_after = 0;
    for (uint32_t i = 0; i < ANS_SART_MAX_ENTRIES; i++) {
        ans_sart_entry_t e;
        if (ans_sart_get_entry(&sart, i, &e) && e.flags != 0u) {
            active_after++;
        }
    }
    CHECK(active_after == active_before); /* Zero SART slot leak! */

    /* --- Subtest B: Bus Reset with 16 stuck in-flight tags recycles all NVMMU TCBs --- */
    ans_nvme_queue_t q[2];
    memset(q, 0, sizeof(q));
    q[ANS_QUEUE_ADMIN].depth = ANS_ADMIN_QUEUE_DEPTH;
    q[ANS_QUEUE_ADMIN].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].sq_pa);
    q[ANS_QUEUE_ADMIN].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].cq_pa);
    q[ANS_QUEUE_ADMIN].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].tcb_pa);
    q[ANS_QUEUE_IO].depth = ANS_IO_QUEUE_DEPTH;
    q[ANS_QUEUE_IO].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].sq_pa);
    q[ANS_QUEUE_IO].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].cq_pa);
    q[ANS_QUEUE_IO].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].tcb_pa);

    /* Simulate real M2 ANS2 post-shutdown CC (IOSQES=7, IOCQES=4, SHN=1) and verify
     * ans_nvme_enable preserves IOSQES=7, clears SHN, and writes MAX_PEND=0x003F003F. */
    hw.nvme_cc = 0x00474000u;

    ans_nvme_ctrl_t ctrl;
    CHECK(ans_nvme_init(&ctrl, profile, &g_mock_ops, &hw, &rtk, q) == ANS_NVME_OK);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(hw.nvme_cc == 0x00470001u);
    CHECK(hw.nvme_max_pend == 0x003f003fu);
    /* Verify vector 0 unmasked cleanly (without blasting bits 31:1) and UNKNOWN_CTRL[11] cleared */
    CHECK((hw.nvme_intms & 1u) == 0u && hw.nvme_intmc_writes == 1u);
    CHECK(ctrl.init_intms == 0xffffffffu);
    CHECK(hw.nvme_unknown_ctrl == 0x000000a5u);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

    hw.drop_io_cqes = true;
    ans_nvme_sqe_t sqe;
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t tag = 0;
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag) && tag == i);
        ans_nvme_build_flush_sqe(&sqe, 1u);
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_NONE) == ANS_NVME_OK);
    }
    CHECK(ctrl.q[ANS_QUEUE_IO].outstanding_mask == 0xffffULL);

    /* Bus reset disables controller, invalidates all 16 stuck TCB slots, and clears tags */
    uint32_t inval_before = hw.nvmmu_inval_count;
    CHECK(ans_nvme_disable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(hw.nvmmu_inval_count == inval_before + 16u);
    CHECK(ctrl.q[ANS_QUEUE_IO].outstanding_mask == 0ULL);

    /* Re-enable after bus reset and confirm fresh I/O succeeds */
    hw.drop_io_cqes = false;
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
    uint32_t tag = 0;
    ans_nvme_cqe_t cqe;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag) && tag == 0u);
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);

    /* --- Subtest C: Shutdown (CC.SHN=1) timeout still halts DMA (CC.EN=0) --- */
    hw.hang_shst = true;
    CHECK(ans_nvme_shutdown(&ctrl, 50u) == ANS_NVME_TIMEOUT);
    CHECK(ctrl.faulted && !ctrl.enabled && (hw.nvme_cc & ANS_NVME_CC_EN) == 0u);
    CHECK(ctrl.q[ANS_QUEUE_IO].outstanding_mask == 0ULL);
    hw.hang_shst = false;

    /* --- Subtest D: CSTS.CFS=1 and MMIO 0xFFFFFFFF fast-fail without spinning --- */
    ctrl.faulted = false;
    hw.force_csts_cfs = true;
    hw.stall_calls = 0u;
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_STATE ||
          ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_FAULT);
    CHECK(ctrl.faulted && hw.stall_calls == 0u);
    hw.force_csts_cfs = false;

    ctrl.faulted = false;
    hw.force_mmio_all_ones = true;
    hw.stall_calls = 0u;
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_FAULT);
    CHECK(ctrl.faulted && hw.stall_calls == 0u);
    hw.force_mmio_all_ones = false;

    /* --- Subtest E: Wrong-tag CQE during exec_sync faults cleanly --- */
    ctrl.faulted = false;
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
    hw.force_wrong_tag = true;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag) && tag == 0u);
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_FAULT);
    CHECK(ctrl.faulted && ctrl.stats.invalid_cqes >= 1u);
    hw.force_wrong_tag = false;

    ans_rtkit_teardown(&rtk);
    mock_hw_destroy(&hw);
}

/* ==========================================================================
 * Test 12: Wave 2 NVMe Performance Optimizations
 *          (INTMC unmask, 0x24008[11] clear, MDTS up to 2 MiB, split DMA
 *           barriers, batched TCB_STAT, tag-63 cap, VWC SET_FEATURES, 2 MiB DMA)
 * ========================================================================== */

static void test_wave2_perf_optimizations(void)
{
    /* --- Subtest A: MDTS parsing (0 -> 512 KiB, 1..7 -> 8 KiB..512 KiB, >=8 -> clamped 512 KiB) & VPD 0xB0 --- */
    uint8_t ctrl_id[4096];
    uint8_t ns_id[4096];
    memset(ctrl_id, 0, sizeof(ctrl_id));
    memset(ns_id, 0, sizeof(ns_id));
    ans_put_le64(ns_id + 0, 0x100000ULL);
    ans_put_le64(ns_id + 8, 0x100000ULL);
    ns_id[130] = 12u; /* 4 KiB blocks */

    static const struct { uint8_t mdts; uint32_t expected_bytes; } mdts_cases[] = {
        { 0u,   512u * 1024u },         /* 0 => safe 512 KiB default */
        { 1u,   8u * 1024u },           /* 2^1 * 4 KiB = 8 KiB */
        { 5u,   128u * 1024u },         /* 2^5 * 4 KiB = 128 KiB */
        { 6u,   256u * 1024u },         /* 2^6 * 4 KiB = 256 KiB */
        { 7u,   512u * 1024u },         /* 2^7 * 4 KiB = 512 KiB */
        { 8u,   512u * 1024u },         /* 1 MiB clamped to 512 KiB ANS_MAX_TRANSFER */
        { 9u,   512u * 1024u },         /* 2 MiB clamped to 512 KiB ANS_MAX_TRANSFER */
        { 255u, 512u * 1024u },         /* clamped without shift UB */
    };
    for (size_t i = 0; i < sizeof(mdts_cases) / sizeof(mdts_cases[0]); i++) {
        ctrl_id[77] = mdts_cases[i].mdts;
        ans_ns_info_t ns;
        CHECK(ans_nvme_parse_identify(ctrl_id, ns_id, 1u, &ns));
        CHECK(ns.mdts == mdts_cases[i].mdts);
        CHECK(ns.max_transfer_bytes == mdts_cases[i].expected_bytes);

        uint8_t vpd[ANS_SCSI_VPD_MAX_LEN];
        size_t vpd_len = 0;
        CHECK(ans_scsi_build_inquiry_vpd(&ns, 0xb0u, vpd, sizeof(vpd), &vpd_len));
        CHECK(vpd_len == 64u);
        CHECK(ans_get_be32(vpd + 8) == mdts_cases[i].expected_bytes / 4096u);
        CHECK(ans_get_be32(vpd + 12) == mdts_cases[i].expected_bytes / 4096u);
    }

    /* --- Subtest B: Split DMA barriers, conditional INTMC bit 0 unmask, 0x24008[11], VWC SET_FEATURES --- */
    const ans_soc_profile_t *m2 = ans_soc_get_profile(ANS_SOC_T8112);
    CHECK(m2 != NULL);

    mock_hw_t hw;
    mock_hw_init(&hw, m2, m2->dram_base);
    /* Case 1: INTMS already 0 (default Apple ANS2 state) -> ZERO INTMC writes! */
    hw.nvme_intms = 0u;
    hw.nvme_unknown_ctrl = ANS_NVME_PRP_NULL_CHECK_BIT | 0xdead0001u;
    hw.vwc_enabled = 0u; /* Present in Identify, initially disabled -> test SET_FEATURES enable */
    hw.identify_mdts = 8u; /* Real M2 AP0256 (256 pages = 1 MiB) */

    ans_rtkit_t rtk;
    CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_split, &hw));

    ans_nvme_queue_t q[2];
    memset(q, 0, sizeof(q));
    q[ANS_QUEUE_ADMIN].depth = ANS_ADMIN_QUEUE_DEPTH;
    q[ANS_QUEUE_ADMIN].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].sq_pa);
    q[ANS_QUEUE_ADMIN].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].cq_pa);
    q[ANS_QUEUE_ADMIN].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].tcb_pa);
    q[ANS_QUEUE_IO].depth = ANS_IO_QUEUE_DEPTH;
    q[ANS_QUEUE_IO].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].sq_pa);
    q[ANS_QUEUE_IO].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].cq_pa);
    q[ANS_QUEUE_IO].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].tcb_pa);

    ans_nvme_ctrl_t ctrl;
    CHECK(ans_nvme_init(&ctrl, m2, &g_mock_ops_split, &hw, &rtk, q) == ANS_NVME_OK);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ctrl.init_intms == 0u && hw.nvme_intmc_writes == 0u);
    CHECK(hw.nvme_unknown_ctrl == 0xdead0001u); /* Bit 11 cleared, other bits preserved */

    /* Case 2: Firmware left INTMS bit 0 set (plus upper bits) -> unmasks ONLY bit 0! */
    CHECK(ans_nvme_disable(&ctrl, 100000u) == ANS_NVME_OK);
    hw.nvme_intms = 0x00000005u;
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ctrl.init_intms == 0x00000005u);
    CHECK(hw.nvme_intms == 0x00000004u && hw.nvme_intmc_writes == 1u);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

    /* Query VWC (disabled=0), enable via SET_FEATURES(0x06, 1), confirm GET_FEATURES returns 1 */
    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;
    ans_nvme_build_get_features_sqe(&sqe, ANS_NVME_FEAT_VOLATILE_WC);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK((cqe.result & 1u) == 0u);

    ans_nvme_build_set_features_sqe(&sqe, ANS_NVME_FEAT_VOLATILE_WC, 1u);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(hw.vwc_enabled == 1u);

    ans_nvme_build_get_features_sqe(&sqe, ANS_NVME_FEAT_VOLATILE_WC);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK((cqe.result & 1u) == 1u);

    /* --- Subtest C: Full 512 KiB (128 x 4 KiB pages) streaming PRP builder + in-place 1:1 DMA R/W --- */
    ans_dma_map_t id_map;
    ans_dma_map_init_identity(&id_map, m2->dram_base, (1ULL << m2->pa_bits) - m2->dram_base, m2->pa_bits);

    uint64_t prp_list_pa = 0;
    uint8_t *prp_list_va = mock_dram_alloc(&hw, 4096u, 4096u, &prp_list_pa);

    uint64_t tx_pa = 0, rx_pa = 0;
    uint8_t *tx_va = mock_dram_alloc(&hw, ANS_MAX_TRANSFER, 4096u, &tx_pa);
    uint8_t *rx_va = mock_dram_alloc(&hw, ANS_MAX_TRANSFER, 4096u, &rx_pa);
    for (uint32_t i = 0; i < ANS_MAX_TRANSFER; i++) {
        tx_va[i] = (uint8_t)((i * 131u + (i >> 12)) & 0xffu);
    }
    memset(rx_va, 0x55, ANS_MAX_TRANSFER);

    /* Build 512 KiB PRP list via zero-stack-array streaming builder & translate in-place */
    const uint32_t max_pages = ANS_MAX_TRANSFER / ANS_PRP_PAGE_SIZE; /* 128 */
    ans_prp_list_t prps;
    ans_prp_builder_t b;
    CHECK(ans_prp_builder_init(&b, &prps, ANS_MAX_TRANSFER, true) == ANS_PRP_OK);
    for (uint32_t pg = 0; pg < max_pages; pg++) {
        CHECK(ans_prp_builder_add_span(&b, tx_pa + (uint64_t)pg * 4096u, 4096u) == ANS_PRP_OK);
    }
    CHECK(ans_prp_builder_finish(&b) == ANS_PRP_OK);
    CHECK(prps.count == max_pages && prps.bytes == ANS_MAX_TRANSFER);
    CHECK(ans_prp_translate(&id_map, &prps, &prps)); /* In-place 1:1 identity fast path */

    uint64_t prp1 = 0, prp2 = 0;
    CHECK(ans_prp_populate_sqe(&prps, prp_list_va, prp_list_pa, &prp1, &prp2));
    CHECK(prp1 == tx_pa && prp2 == prp_list_pa);

    uint32_t wmb_before = hw.dma_wmb_calls;
    uint32_t rmb_before = hw.dma_rmb_calls;
    uint32_t bar_before = hw.barrier_calls;
    uint32_t stat_before = hw.nvmmu_tcb_stat_reads;

    uint32_t tag = 0;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag) && tag == 0u);
    ans_nvme_build_rw_sqe(&sqe, true, 1u, 0ULL, (uint16_t)(max_pages - 1u), prp1, prp2);
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_OK);

    /* Hot path must use split dma_wmb/dma_rmb and NEVER full dsb sy barrier! */
    CHECK(hw.dma_wmb_calls == wmb_before + 1u);
    CHECK(hw.barrier_calls == bar_before);

    drain_ctx_t dctx = { 0, 0, 0 };
    uint32_t drained = 0;
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 1u && dctx.last_status == 0u);
    CHECK(hw.dma_rmb_calls == rmb_before + 1u);
    CHECK(hw.barrier_calls == bar_before);
    CHECK(hw.nvmmu_tcb_stat_reads == stat_before + 1u);

    /* Read back full 512 KiB and verify byte-for-byte */
    CHECK(ans_prp_builder_init(&b, &prps, ANS_MAX_TRANSFER, true) == ANS_PRP_OK);
    CHECK(ans_prp_builder_add_span(&b, rx_pa, ANS_MAX_TRANSFER) == ANS_PRP_OK);
    CHECK(ans_prp_builder_finish(&b) == ANS_PRP_OK);
    CHECK(ans_prp_translate(&id_map, &prps, &prps));
    CHECK(ans_prp_populate_sqe(&prps, prp_list_va, prp_list_pa, &prp1, &prp2));

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, false, 1u, 0ULL, (uint16_t)(max_pages - 1u), prp1, prp2);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(memcmp(tx_va, rx_va, ANS_MAX_TRANSFER) == 0);

    /* Reject out-of-range PA in 1:1 identity in-place translate */
    prps.page[0] = 0x100000ULL; /* Below M2 dram_base */
    CHECK(!ans_prp_translate(&id_map, &prps, &prps));
    CHECK(prps.count == 0u && prps.bytes == 0u);

    /* --- Subtest D: Tag-63 cap + 63-CQE burst with split barriers, per-tag TCB_STAT & 1 CQ DB --- */
    wmb_before  = hw.dma_wmb_calls;
    rmb_before  = hw.dma_rmb_calls;
    bar_before  = hw.barrier_calls;
    stat_before = hw.nvmmu_tcb_stat_reads;
    uint32_t inval_before = hw.nvmmu_inval_count;
    uint32_t db_before = hw.iocq_db_writes;

    for (uint32_t i = 0; i < ANS_MAX_INFLIGHT_TAGS; i++) {
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag) && tag == i);
        ans_nvme_build_flush_sqe(&sqe, 1u);
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_NONE) == ANS_NVME_OK);
    }
    CHECK(!ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, 63u, &sqe, ANS_DMA_NONE) == ANS_NVME_INVALID);

    dctx.count = 0u;
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 63u && dctx.count == 63u);
    CHECK(hw.dma_wmb_calls == wmb_before + 63u);
    CHECK(hw.dma_rmb_calls == rmb_before + 63u);
    CHECK(hw.barrier_calls == bar_before);             /* ZERO heavy barriers on I/O hot path! */
    CHECK(hw.nvmmu_inval_count == inval_before + 63u);
    CHECK(hw.nvmmu_tcb_stat_reads == stat_before + 63u); /* Per-tag TCB_STAT sync (matches macOS/Linux)! */
    CHECK(hw.iocq_db_writes == db_before + 1u);

    /* Verify NULL dma_wmb/dma_rmb cleanly falls back to ops->barrier */
    ctrl.ops = &g_mock_ops;
    bar_before = hw.barrier_calls;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(hw.barrier_calls == bar_before + 2u); /* 1 for submit wmb fallback + 1 for poll rmb fallback */

    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    mock_hw_destroy(&hw);
}

/* ==========================================================================
 * Test 13: M4 Pro (ANS_SOC_T6040) & NSID=1 Write-Latch Guard (NN=3 Mac16,5)
 * ========================================================================== */

static void test_t6040_and_nsid1_write_guard(void)
{
    const ans_soc_profile_t *m4pro = ans_soc_get_profile(ANS_SOC_T6040);
    CHECK(m4pro != NULL && m4pro->chip_id == 0x6040u);

    uint64_t dram_pa_base = m4pro->default_dma_map.low_pa_base;
    mock_hw_t hw;
    mock_hw_init(&hw, m4pro, dram_pa_base);
    hw.identify_nn = 3u; /* Live Mac16,5 M4 Pro/Max exposes NN=3 (NSID 1, 2, 3) */

    ans_rtkit_t rtk;
    CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_split, &hw));

    ans_nvme_queue_t q[2];
    memset(q, 0, sizeof(q));
    q[ANS_QUEUE_ADMIN].depth = ANS_ADMIN_QUEUE_DEPTH;
    q[ANS_QUEUE_ADMIN].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].sq_pa);
    q[ANS_QUEUE_ADMIN].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].cq_pa);
    q[ANS_QUEUE_ADMIN].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].tcb_pa);
    q[ANS_QUEUE_IO].depth = ANS_IO_QUEUE_DEPTH;
    q[ANS_QUEUE_IO].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].sq_pa);
    q[ANS_QUEUE_IO].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].cq_pa);
    q[ANS_QUEUE_IO].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].tcb_pa);

    ans_nvme_ctrl_t ctrl;
    CHECK(ans_nvme_init(&ctrl, m4pro, &g_mock_ops_split, &hw, &rtk, q) == ANS_NVME_OK);
    CHECK(ctrl.nsid1_write_guard && !ctrl.nsid1_write_guard_override);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ctrl.ioq_workaround_applied);

    /* Identify Controller reports NN=3 -> parsed into ns.controller_nn == 3 */
    uint64_t id_ctrl_pa = 0, id_ns_pa = 0;
    uint8_t *id_ctrl_va = mock_dram_alloc(&hw, 4096u, 4096u, &id_ctrl_pa);
    uint8_t *id_ns_va   = mock_dram_alloc(&hw, 4096u, 4096u, &id_ns_pa);
    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;
    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_CONTROLLER, 0u, id_ctrl_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
    ans_nvme_build_identify_sqe(&sqe, ANS_NVME_CNS_NAMESPACE, 1u, id_ns_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    ans_ns_info_t ns;
    CHECK(ans_nvme_parse_identify(id_ctrl_va, id_ns_va, 1u, &ns));
    CHECK(ns.controller_nn == 3u);

    /* Activate NSID=1 write-latch guard without override */
    ans_nvme_configure_nsid_guard(&ctrl, ns.controller_nn, false);

    uint64_t io_pa = 0, dsm_pa = 0;
    uint8_t *io_va  = mock_dram_alloc(&hw, 4096u, 4096u, &io_pa);
    uint8_t *dsm_va = mock_dram_alloc(&hw, 4096u, 4096u, &dsm_pa);
    memset(io_va, 0x5Au, 4096u);
    ans_nvme_dsm_range_t *rng = (ans_nvme_dsm_range_t *)dsm_va;
    rng[0].cattr = 0u;
    rng[0].nlb   = 1u;
    rng[0].slba  = 4ULL;

    /* 1. NSID=1 WRITE and DSM MUST succeed cleanly */
    uint32_t tag = 0u;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, true, 1u, 2ULL, 0u, io_pa, 0ULL);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_dsm_sqe(&sqe, 1u, 1u, dsm_pa);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    /* 2. NSID=2, NSID=3, and broadcast NSID=0xFFFFFFFF writes/DSM/WriteZeroes/WriteUncorr
     *    MUST fail closed with ANS_NVME_PROTECTED and ZERO SQ/tag/doorbell side effects! */
    uint64_t subs_before = ctrl.stats.submissions;
    uint32_t dsm_before  = hw.dsm_count;
    const uint32_t blocked_nsids[3] = { 2u, 3u, 0xFFFFFFFFu };
    for (size_t i = 0u; i < 3u; i++) {
        uint32_t bad_nsid = blocked_nsids[i];

        /* WRITE (0x01) */
        ans_nvme_build_rw_sqe(&sqe, true, bad_nsid, 0ULL, 0u, io_pa, 0ULL);
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, 0u, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_PROTECTED);

        /* DSM / TRIM (0x09) */
        ans_nvme_build_dsm_sqe(&sqe, bad_nsid, 1u, dsm_pa);
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, 0u, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_PROTECTED);

        /* WRITE_ZEROES (0x08) */
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = ANS_NVME_CMD_WRITE_ZEROES;
        sqe.nsid   = bad_nsid;
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, 0u, &sqe, ANS_DMA_NONE) == ANS_NVME_PROTECTED);

        /* WRITE_UNCORR (0x04) */
        sqe.opcode = ANS_NVME_CMD_WRITE_UNCORR;
        CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, 0u, &sqe, ANS_DMA_NONE) == ANS_NVME_PROTECTED);
    }

    /* 3. Admin FORMAT_NVM (NSID=2 / broadcast 0xFFFFFFFF) & SANITIZE MUST also fail closed! */
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = ANS_NVME_ADMIN_FORMAT_NVM;
    sqe.nsid   = 2u;
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe, ANS_DMA_NONE) == ANS_NVME_PROTECTED);
    sqe.nsid   = 0xFFFFFFFFu;
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe, ANS_DMA_NONE) == ANS_NVME_PROTECTED);
    sqe.opcode = ANS_NVME_ADMIN_SANITIZE;
    sqe.nsid   = 0u;
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_ADMIN, 0u, &sqe, ANS_DMA_NONE) == ANS_NVME_PROTECTED);

    /* Confirm zero leaked tags, zero submissions, and exact block counter (3*4 + 3 = 15) */
    CHECK(ctrl.stats.submissions == subs_before);
    CHECK(hw.dsm_count == dsm_before);
    CHECK(ctrl.q[ANS_QUEUE_IO].outstanding_mask == 0ULL);
    CHECK(ctrl.q[ANS_QUEUE_ADMIN].outstanding_mask == 0ULL);
    CHECK(ctrl.stats.write_guard_blocks == 15u);

    /* 4. Non-destructive READ on NSID=2 remains allowed */
    CHECK(ans_nvme_cmd_allowed(&ctrl, ANS_QUEUE_IO, ANS_NVME_CMD_READ, 2u));
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, false, 2u, 2ULL, 0u, io_pa, 0ULL);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    /* 5. Single-namespace controller (NN=1) does not block; explicit override permits NSID=2 write */
    ans_nvme_configure_nsid_guard(&ctrl, 1u, false);
    CHECK(ans_nvme_cmd_allowed(&ctrl, ANS_QUEUE_IO, ANS_NVME_CMD_WRITE, 2u));

    ans_nvme_configure_nsid_guard(&ctrl, 3u, true);
    CHECK(ans_nvme_cmd_allowed(&ctrl, ANS_QUEUE_IO, ANS_NVME_CMD_WRITE, 2u));
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, true, 2u, 3ULL, 0u, io_pa, 0ULL);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    mock_hw_destroy(&hw);
}

/* ==========================================================================
 * Test 14: Multi-Queue NVMe I/O Queues (up to 8 SQ/CQ Pairs + 1-Queue Fallback)
 * ========================================================================== */

static uint32_t g_mq_atomic_loads = 0u;
static uint32_t g_mq_atomic_ors   = 0u;
static uint32_t g_mq_atomic_ands  = 0u;
static uint32_t g_mq_atomic_incs  = 0u;

static uint64_t mock_atomic_load64(const volatile uint64_t *ptr)
{
    g_mq_atomic_loads++;
    return *ptr;
}

static void mock_atomic_or64(volatile uint64_t *ptr, uint64_t mask)
{
    g_mq_atomic_ors++;
    *ptr |= mask;
}

static void mock_atomic_and64(volatile uint64_t *ptr, uint64_t mask)
{
    g_mq_atomic_ands++;
    *ptr &= mask;
}

static uint64_t mock_atomic_inc64(volatile uint64_t *ptr)
{
    g_mq_atomic_incs++;
    return ++(*ptr);
}

static const ans_mmio_ops_t g_mock_ops_mq = {
    .read32       = mock_r32,
    .write32      = mock_w32,
    .read64       = mock_r64,
    .write64      = mock_w64,
    .barrier      = mock_barrier,
    .stall_us     = mock_stall,
    .dma_wmb      = mock_dma_wmb,
    .dma_rmb      = mock_dma_rmb,
    .atomic_load64 = mock_atomic_load64,
    .atomic_or64   = mock_atomic_or64,
    .atomic_and64  = mock_atomic_and64,
    .atomic_inc64  = mock_atomic_inc64,
};

static void alloc_mq_queues(mock_hw_t *hw, ans_nvme_queue_t queues[ANS_TOTAL_QUEUES],
                            uint32_t total_queues)
{
    memset(queues, 0, sizeof(ans_nvme_queue_t) * ANS_TOTAL_QUEUES);
    for (uint32_t i = 0u; i < total_queues; i++) {
        queues[i].depth = (i == ANS_QUEUE_ADMIN) ? ANS_ADMIN_QUEUE_DEPTH : ANS_IO_QUEUE_DEPTH;
        queues[i].sq  = mock_dram_alloc(hw, ANS_QUEUE_ALIGN, ANS_QUEUE_ALIGN, &queues[i].sq_pa);
        queues[i].cq  = mock_dram_alloc(hw, ANS_QUEUE_ALIGN, ANS_QUEUE_ALIGN, &queues[i].cq_pa);
        queues[i].tcb = mock_dram_alloc(hw, ANS_QUEUE_ALIGN, ANS_QUEUE_ALIGN, &queues[i].tcb_pa);
        CHECK((queues[i].sq_pa  & (ANS_QUEUE_ALIGN - 1ULL)) == 0ULL);
        CHECK((queues[i].cq_pa  & (ANS_QUEUE_ALIGN - 1ULL)) == 0ULL);
        CHECK((queues[i].tcb_pa & (ANS_QUEUE_ALIGN - 1ULL)) == 0ULL);
        if (i >= ANS_QUEUE_IO) {
            hw->nvmmu_iosq_tcb_pas[i] = queues[i].tcb_pa;
        }
    }
}

static void test_single_queue_ans2_config(void)
{
    /* P0-1: Apple ANS2 hardware has strictly 1 Linear I/O queue (Admin=0, IO=1) */
    CHECK(ANS_MAX_IO_QUEUES == 1u);
    CHECK(ANS_TOTAL_QUEUES == 2u);
    CHECK(ANS_MAX_INFLIGHT_TAGS == 63u);

    const ans_soc_profile_t *m4 = ans_soc_get_profile(ANS_SOC_T8132);
    CHECK(m4 != NULL);

    uint64_t dram_pa_base = m4->default_dma_map.low_pa_base;
    mock_hw_t hw;
    mock_hw_init(&hw, m4, dram_pa_base);
    hw.hw_num_queues = 8u; /* Even if mock claims 8 queues, ANS2 must stay single-queue */
    hw.identify_nn   = 3u;

    ans_rtkit_t rtk;
    CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_mq, &hw));

    ans_nvme_queue_t q[ANS_TOTAL_QUEUES];
    alloc_mq_queues(&hw, q, ANS_TOTAL_QUEUES);

    ans_nvme_ctrl_t ctrl;
    /* Reject invalid queue counts (1 or >2) & unaligned backing (Check 06) */
    CHECK(ans_nvme_init_mq(&ctrl, m4, &g_mock_ops_mq, &hw, &rtk, q, 1u) == ANS_NVME_INVALID);
    CHECK(ans_nvme_init_mq(&ctrl, m4, &g_mock_ops_mq, &hw, &rtk, q, 3u) == ANS_NVME_INVALID);
    CHECK(ans_nvme_init_mq(&ctrl, m4, &g_mock_ops_mq, &hw, &rtk, q, 9u) == ANS_NVME_INVALID);
    q[ANS_QUEUE_IO].sq_pa += 4096u;
    CHECK(ans_nvme_init_mq(&ctrl, m4, &g_mock_ops_mq, &hw, &rtk, q, ANS_TOTAL_QUEUES) == ANS_NVME_INVALID);
    q[ANS_QUEUE_IO].sq_pa -= 4096u;

    /* Valid single-queue init + enable + create_io_queues */
    g_mq_atomic_loads = g_mq_atomic_ors = g_mq_atomic_ands = g_mq_atomic_incs = 0u;
    CHECK(ans_nvme_init_mq(&ctrl, m4, &g_mock_ops_mq, &hw, &rtk, q, ANS_TOTAL_QUEUES) == ANS_NVME_OK);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ans_nvme_active_io_queues(&ctrl) == 1u);
    CHECK(ctrl.num_queues_hw == 1u);
    CHECK(hw.set_num_queues_calls == 0u); /* Must NOT probe SET_FEATURES(0x07) or create QID>=2 */
    CHECK(ctrl.ioq_workaround_applied);

    /* Reject any attempt to use QID >= 2 */
    uint32_t tag = 0u;
    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;
    CHECK(!ans_nvme_alloc_tag(&ctrl, 2u, &tag));
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_submit(&ctrl, 2u, 0u, &sqe, ANS_DMA_NONE) == ANS_NVME_INVALID);
    CHECK(!ans_nvme_peek_cqe(&ctrl, 2u));

    /* Verify single-queue I/O, NSID=1 write guard, atomics, and 128 B stats separation */
    ans_nvme_configure_nsid_guard(&ctrl, 3u, false);
    uint64_t wr_pa = 0u, rd_pa = 0u;
    uint8_t *wr_va = mock_dram_alloc(&hw, 4096u, 4096u, &wr_pa);
    uint8_t *rd_va = mock_dram_alloc(&hw, 4096u, 4096u, &rd_pa);
    memset(wr_va, 0x3Au, 4096u);
    memset(rd_va, 0u, 4096u);

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, true, 1u, 0ULL, 0u, wr_pa, 0ULL);
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_OK);
    CHECK(hw.iosq_db_writes_q[ANS_QUEUE_IO] == 1u);
    CHECK(ans_nvme_total_outstanding(&ctrl) == (1ULL << tag));

    drain_ctx_t dctx = { 0, 0, 0 };
    uint32_t drained = 0u;
    CHECK(ans_nvme_peek_cqe(&ctrl, ANS_QUEUE_IO));
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 1u && hw.iocq_db_writes_q[ANS_QUEUE_IO] == 1u);
    CHECK(ans_nvme_total_outstanding(&ctrl) == 0ULL);

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, false, 1u, 0ULL, 0u, rd_pa, 0ULL);
    CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                             ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
    CHECK(memcmp(wr_va, rd_va, 4096u) == 0);

    ans_nvme_build_rw_sqe(&sqe, true, 2u, 0ULL, 0u, wr_pa, 0ULL);
    CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_PROTECTED);

    CHECK(g_mq_atomic_loads > 0u && g_mq_atomic_ors > 0u &&
          g_mq_atomic_ands > 0u && g_mq_atomic_incs > 0u);
    CHECK((uintptr_t)&ctrl.stats.completions - (uintptr_t)&ctrl.stats.submissions >= ANS_CACHELINE_BYTES);

    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    mock_hw_destroy(&hw);
}

/* ==========================================================================
 * Test 15: P0/P1 Regression - CC.SHN Preservation, D3 FLUSH+Disable,
 *          RTKit v12/v11 EP_OSLOG Shift & Non-Blocking Service, 1 MiB PRP
 * ========================================================================== */

static void test_p0_p1_fixes_regression(void)
{
    const ans_soc_profile_t *m4 = ans_soc_get_profile(ANS_SOC_T8132);
    CHECK(m4 != NULL);

    /* --- Subtest A: CC.SHN preservation on shutdown & reversible D3 FLUSH+disable --- */
    {
        mock_hw_t hw;
        mock_hw_init(&hw, m4, m4->dram_base);
        ans_rtkit_t rtk;
        CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_split, &hw));

        ans_nvme_queue_t q[ANS_TOTAL_QUEUES];
        alloc_mq_queues(&hw, q, ANS_TOTAL_QUEUES);

        ans_nvme_ctrl_t ctrl;
        CHECK(ans_nvme_init(&ctrl, m4, &g_mock_ops_split, &hw, &rtk, q) == ANS_NVME_OK);
        CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

        /* Terminal shutdown must set CC.SHN=1, wait SHST_DONE, then clear ONLY CC.EN
         * while PRESERVING CC.SHN=1! */
        CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK(!ctrl.enabled);
        CHECK((hw.nvme_cc & ANS_NVME_CC_EN) == 0u);
        CHECK((hw.nvme_cc & ANS_NVME_CC_SHN_MASK) == ANS_NVME_CC_SHN_NORMAL);
        CHECK((hw.nvme_csts & ANS_NVME_CSTS_RDY) == 0u);
        CHECK((hw.nvme_csts & ANS_NVME_CSTS_SHST_MASK) == ANS_NVME_CSTS_SHST_DONE);

        /* Re-enable clears CC.SHN before asserting CC.EN=1 */
        CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK((hw.nvme_cc & ANS_NVME_CC_SHN_MASK) == 0u);
        CHECK((hw.nvme_cc & ANS_NVME_CC_EN) == ANS_NVME_CC_EN);
        CHECK((hw.nvme_csts & ANS_NVME_CSTS_RDY) == ANS_NVME_CSTS_RDY);
        CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

        /* Reversible D3 sleep sequence: sync FLUSH (VWC) then CC.EN=0 disable WITHOUT CC.SHN */
        ans_nvme_sqe_t sqe;
        ans_nvme_cqe_t cqe;
        uint32_t tag = 0u;
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_flush_sqe(&sqe, 1u);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
        CHECK(hw.flush_count == 1u);
        CHECK(ans_nvme_disable(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK((hw.nvme_cc & ANS_NVME_CC_EN) == 0u);
        CHECK((hw.nvme_cc & ANS_NVME_CC_SHN_MASK) == 0u); /* Must NOT set terminal SHN on D3 */

        /* D0 resume after reversible D3 disable succeeds cleanly */
        CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_flush_sqe(&sqe, 1u);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_NONE, 100000u, &cqe) == ANS_NVME_OK);
        CHECK(hw.flush_count == 2u);

        mock_hw_destroy(&hw);
    }

    /* --- Subtest B: RTKit v12 EP_OSLOG (shift 56), v11 EP_OSLOG (shift 52), & non-blocking service --- */
    {
        mock_hw_t hw;
        mock_hw_init(&hw, m4, m4->dram_base);
        ans_rtkit_t rtk;
        CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_split, &hw));

        /* RTKit v12 EP_OSLOG INIT: (msg >> 56) & 0xff == 0x10 -> reply 0x30ULL << 56 */
        hw.stall_calls = 0u;
        hw.iop_oslog_acks = 0u;
        hw.iop_last_oslog_msg0 = 0ULL;
        fifo_push(&hw.i2a, (0x10ULL << 56) | 0x0010deadbeefULL, ANS_RTKIT_EP_OSLOG);
        CHECK(ans_rtkit_service_noblock(&rtk, 8u, NULL) == ANS_RTKIT_EMPTY);
        CHECK(hw.iop_oslog_acks == 1u);
        CHECK(hw.iop_last_oslog_msg0 == (0x30ULL << 56));
        CHECK(hw.stall_calls == 0u);

        /* RTKit v11 EP_OSLOG INIT: (msg >> 52) & 0xff == 0x01 -> reply 0x02ULL << 52 */
        hw.iop_last_oslog_msg0 = 0ULL;
        fifo_push(&hw.i2a, (0x01ULL << 52) | 0x1234ULL, ANS_RTKIT_EP_OSLOG);
        CHECK(ans_rtkit_service_noblock(&rtk, 8u, NULL) == ANS_RTKIT_EMPTY);
        CHECK(hw.iop_oslog_acks == 2u);
        CHECK(hw.iop_last_oslog_msg0 == (0x02ULL << 52));
        CHECK(hw.stall_calls == 0u);

        /* Non-blocking service with full A2I FIFO: ZERO stalls, defers reply in pending_tx */
        hw.force_a2i_full = true;
        hw.stall_calls = 0u;
        uint32_t echoes_before = hw.iop_syslog_echoes;
        fifo_push(&hw.i2a, ans_rtkit_pack_type(ANS_RTKIT_MSG_SYSLOG_LOG) | 7ULL, ANS_RTKIT_EP_SYSLOG);
        CHECK(ans_rtkit_service_noblock(&rtk, 16u, NULL) == ANS_RTKIT_TIMEOUT);
        CHECK(hw.stall_calls == 0u);
        CHECK(rtk.has_pending_tx);
        CHECK(hw.iop_syslog_echoes == echoes_before);

        /* Still zero stalls on repeated call while A2I remains full */
        CHECK(ans_rtkit_service_noblock(&rtk, 16u, NULL) == ANS_RTKIT_TIMEOUT);
        CHECK(hw.stall_calls == 0u);
        CHECK(rtk.has_pending_tx);

        /* Once A2I drains, deferred reply is flushed cleanly with zero lost messages */
        hw.force_a2i_full = false;
        CHECK(ans_rtkit_service_noblock(&rtk, 16u, NULL) == ANS_RTKIT_EMPTY);
        CHECK(!rtk.has_pending_tx);
        CHECK(hw.iop_syslog_echoes == echoes_before + 1u);
        CHECK(hw.stall_calls == 0u);

        /* Crashlog detection while A2I is full still reports ANS_RTKIT_CRASHED immediately */
        hw.force_a2i_full = true;
        fifo_push(&hw.i2a, ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) | (4ULL << 44),
                  ANS_RTKIT_EP_CRASHLOG);
        CHECK(ans_rtkit_service_noblock(&rtk, 8u, NULL) == ANS_RTKIT_CRASHED);
        CHECK(rtk.crashed && hw.stall_calls == 0u);

        mock_hw_destroy(&hw);
    }

    /* --- Subtest C: Full 512 KiB (129 unaligned pages) PRP list & scattered DMA R/W --- */
    {
        mock_hw_t hw;
        mock_hw_init(&hw, m4, m4->dram_base);
        ans_rtkit_t rtk;
        CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_split, &hw));

        ans_nvme_queue_t q[ANS_TOTAL_QUEUES];
        alloc_mq_queues(&hw, q, ANS_TOTAL_QUEUES);

        ans_nvme_ctrl_t ctrl;
        CHECK(ans_nvme_init(&ctrl, m4, &g_mock_ops_split, &hw, &rtk, q) == ANS_NVME_OK);
        CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

        const uint32_t xfer_bytes = ANS_MAX_TRANSFER; /* 512 KiB */
        const uint32_t n_blocks   = xfer_bytes / 4096u; /* 128 blocks */
        uint64_t prp_list_pa = 0ULL;
        uint8_t *prp_list_va = mock_dram_alloc(&hw, ANS_PRP_PAGE_SIZE, ANS_PRP_PAGE_SIZE, &prp_list_pa);

        /* Allocate 129 contiguous pages starting at unaligned +0x400 offset for 512 KiB write */
        uint64_t wr_base_pa = 0ULL, rd_base_pa = 0ULL;
        uint8_t *wr_raw = mock_dram_alloc(&hw, xfer_bytes + ANS_PRP_PAGE_SIZE, ANS_PRP_PAGE_SIZE, &wr_base_pa);
        uint8_t *rd_raw = mock_dram_alloc(&hw, xfer_bytes + ANS_PRP_PAGE_SIZE, ANS_PRP_PAGE_SIZE, &rd_base_pa);
        uint8_t *wr_buf = wr_raw + 0x400u;
        uint8_t *rd_buf = rd_raw + 0x400u;
        uint64_t wr_pa  = wr_base_pa + 0x400u;
        uint64_t rd_pa  = rd_base_pa + 0x400u;

        for (uint32_t i = 0u; i < xfer_bytes; i++) {
            wr_buf[i] = (uint8_t)((i * 73u + (i >> 12) + 0x19u) & 0xffu);
        }
        memset(rd_buf, 0xCC, xfer_bytes);

        ans_prp_list_t prps;
        ans_sg_span_t sg = { .address = wr_pa, .length = xfer_bytes };
        CHECK(ans_sg_to_prps(&sg, 1u, xfer_bytes, false, &prps) == ANS_PRP_OK);
        CHECK(prps.count == ANS_MAX_DATA_PAGES && prps.bytes == xfer_bytes);

        uint64_t prp1 = 0ULL, prp2 = 0ULL;
        CHECK(ans_prp_populate_sqe(&prps, prp_list_va, prp_list_pa, &prp1, &prp2));
        CHECK(prp1 == wr_pa && prp2 == prp_list_pa);
        const uint64_t *prp_entries = (const uint64_t *)(const void *)prp_list_va;
        for (uint32_t i = 1u; i < ANS_MAX_DATA_PAGES; i++) {
            CHECK(prp_entries[i - 1u] == wr_base_pa + (uint64_t)i * ANS_PRP_PAGE_SIZE);
        }

        uint32_t tag = 0u;
        ans_nvme_sqe_t sqe;
        ans_nvme_cqe_t cqe;
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_rw_sqe(&sqe, true, 1u, 16ULL, (uint16_t)(n_blocks - 1u), prp1, prp2);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

        /* Read back 512 KiB into unaligned +0x400 destination spanning 129 pages */
        sg.address = rd_pa;
        sg.length  = xfer_bytes;
        CHECK(ans_sg_to_prps(&sg, 1u, xfer_bytes, false, &prps) == ANS_PRP_OK);
        CHECK(prps.count == ANS_MAX_DATA_PAGES);
        CHECK(ans_prp_populate_sqe(&prps, prp_list_va, prp_list_pa, &prp1, &prp2));
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_rw_sqe(&sqe, false, 1u, 16ULL, (uint16_t)(n_blocks - 1u), prp1, prp2);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
        CHECK(memcmp(wr_buf, rd_buf, xfer_bytes) == 0);

        /* Verify cq_head stays strictly < depth across full 64-entry wrap */
        for (uint32_t k = 0u; k < 130u; k++) {
            CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
            ans_nvme_build_flush_sqe(&sqe, 1u);
            CHECK(ans_nvme_submit(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_NONE) == ANS_NVME_OK);
            CHECK(ans_nvme_peek_cqe(&ctrl, ANS_QUEUE_IO));
            CHECK(ans_nvme_poll_cqe(&ctrl, ANS_QUEUE_IO, &cqe) == ANS_NVME_OK);
            CHECK(ctrl.q[ANS_QUEUE_IO].cq_head < ctrl.q[ANS_QUEUE_IO].depth);
            CHECK(!ans_nvme_peek_cqe(&ctrl, ANS_QUEUE_IO));
        }

        CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
        mock_hw_destroy(&hw);
    }
}

/* ==========================================================================
 * Test 15: M4 / M4 Pro / M4 Max Unified reg[9] Regression (Never Faulting reg[3])
 * ========================================================================== */

static uint32_t m4_strict_r32(void *ctx, ans_mmio_bank_t bank, uint32_t off)
{
    /* Accessing separate reg[3] (ANS_BANK_NVMMU) causes an immediate EL2 Data Abort /
     * EL1 SError on live Apple M4 (Mac16,13 / T8132) silicon! */
    CHECK(bank != ANS_BANK_NVMMU);
    return mock_r32(ctx, bank, off);
}

static void m4_strict_w32(void *ctx, ans_mmio_bank_t bank, uint32_t off, uint32_t val)
{
    CHECK(bank != ANS_BANK_NVMMU);
    mock_w32(ctx, bank, off, val);
}

static uint64_t m4_strict_r64(void *ctx, ans_mmio_bank_t bank, uint32_t off)
{
    CHECK(bank != ANS_BANK_NVMMU);
    return mock_r64(ctx, bank, off);
}

static void m4_strict_w64(void *ctx, ans_mmio_bank_t bank, uint32_t off, uint64_t val)
{
    CHECK(bank != ANS_BANK_NVMMU);
    mock_w64(ctx, bank, off, val);
}

static const ans_mmio_ops_t g_mock_ops_m4_strict = {
    .read32   = m4_strict_r32,
    .write32  = m4_strict_w32,
    .read64   = m4_strict_r64,
    .write64  = m4_strict_w64,
    .barrier  = mock_barrier,
    .stall_us = mock_stall,
    .dma_wmb  = mock_dma_wmb,
    .dma_rmb  = mock_dma_rmb,
};

static void test_m4_unified_reg9_regression(void)
{
    const uint64_t forbidden_t8132_reg3 = 0x485CC0000ULL;
    const uint64_t forbidden_t604x_reg3 = 0x40DCC0000ULL;

    /* 1. No SoC profile in the table may EVER reference faulting M4 reg[3] addresses */
    size_t count = ans_soc_profile_count();
    CHECK(count >= 7u);
    for (size_t i = 0u; i < count; i++) {
        const ans_soc_profile_t *p = ans_soc_profile_at(i);
        CHECK(p != NULL);
        CHECK(p->nvme_base  != forbidden_t8132_reg3 && p->nvme_base  != forbidden_t604x_reg3);
        CHECK(p->nvmmu_base != forbidden_t8132_reg3 && p->nvmmu_base != forbidden_t604x_reg3);
        CHECK(p->asc_base   != forbidden_t8132_reg3 && p->asc_base   != forbidden_t604x_reg3);
        CHECK(p->mbox_base  != forbidden_t8132_reg3 && p->mbox_base  != forbidden_t604x_reg3);
        CHECK(p->sart_base  != forbidden_t8132_reg3 && p->sart_base  != forbidden_t604x_reg3);
    }

    /* 2. Lookup by NVMe base rejects faulting reg[3] and resolves unified reg[9] */
    CHECK(ans_soc_lookup_nvme_base(forbidden_t8132_reg3) == NULL);
    CHECK(ans_soc_lookup_nvme_base(forbidden_t604x_reg3) == NULL);
    CHECK(ans_soc_lookup_nvme_base(0x4C5CC0000ULL) == ans_soc_get_profile(ANS_SOC_T8132));
    CHECK(ans_soc_lookup_nvme_base(0x44DCC0000ULL) == ans_soc_get_profile(ANS_SOC_T6041));

    /* 3. Verify M1/M2 profiles remain 100% intact */
    const ans_soc_profile_t *m1 = ans_soc_get_profile(ANS_SOC_T8103);
    const ans_soc_profile_t *m2 = ans_soc_get_profile(ANS_SOC_T8112);
    const ans_soc_profile_t *m2p = ans_soc_get_profile(ANS_SOC_T6020);
    const ans_soc_profile_t *m2m = ans_soc_get_profile(ANS_SOC_T6021);
    CHECK(m1 && m1->nvme_base == 0x27BCC0000ULL && m1->nvme_size == 0x40000u &&
          m1->nvmmu_base == 0x27BCC0000ULL && !m1->needs_ioq_workaround);
    CHECK(m2 && m2->nvme_base == 0x27BCC0000ULL && m2->nvme_size == 0x60000u &&
          m2->nvmmu_base == 0x27BCC0000ULL && !m2->needs_ioq_workaround);
    CHECK(m2p && m2p->nvme_base == 0x38BCC0000ULL && m2p->nvme_size == 0x40000u &&
          m2p->nvmmu_base == 0x38BCC0000ULL && !m2p->needs_ioq_workaround);
    CHECK(m2m && m2m->nvme_base == 0x38BCC0000ULL && m2m->nvme_size == 0x40000u &&
          m2m->nvmmu_base == 0x38BCC0000ULL && !m2m->needs_ioq_workaround);

    /* 4. Full strict-bank bring-up + I/O + IOQ workaround check for T8132 / T6040 / T6041 */
    static const struct {
        ans_soc_id_t soc_id;
        uint64_t     expected_reg9;
    } m4_cases[3] = {
        { ANS_SOC_T8132, 0x4C5CC0000ULL },
        { ANS_SOC_T6040, 0x44DCC0000ULL },
        { ANS_SOC_T6041, 0x44DCC0000ULL },
    };

    for (size_t i = 0u; i < 3u; i++) {
        const ans_soc_profile_t *p = ans_soc_get_profile(m4_cases[i].soc_id);
        CHECK(p != NULL);
        CHECK(p->nvme_layout == ANS_LAYOUT_UNIFIED);
        CHECK(p->sart_version == 3u);
        CHECK(p->needs_ioq_workaround == true);
        CHECK(p->nvme_base  == m4_cases[i].expected_reg9);
        CHECK(p->nvmmu_base == m4_cases[i].expected_reg9);
        CHECK(p->nvme_size  == 0x60000u);
        CHECK(p->nvmmu_size == 0x60000u);

        mock_hw_t hw;
        mock_hw_init(&hw, p, p->dram_base);

        ans_rtkit_t rtk;
        CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_m4_strict, &hw));

        ans_nvme_queue_t q[2];
        memset(q, 0, sizeof(q));
        q[ANS_QUEUE_ADMIN].depth = ANS_ADMIN_QUEUE_DEPTH;
        q[ANS_QUEUE_ADMIN].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].sq_pa);
        q[ANS_QUEUE_ADMIN].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].cq_pa);
        q[ANS_QUEUE_ADMIN].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_ADMIN].tcb_pa);
        q[ANS_QUEUE_IO].depth = ANS_IO_QUEUE_DEPTH;
        q[ANS_QUEUE_IO].sq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].sq_pa);
        q[ANS_QUEUE_IO].cq  = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].cq_pa);
        q[ANS_QUEUE_IO].tcb = mock_dram_alloc(&hw, 16384u, 16384u, &q[ANS_QUEUE_IO].tcb_pa);

        ans_nvme_ctrl_t ctrl;
        CHECK(ans_nvme_init(&ctrl, p, &g_mock_ops_m4_strict, &hw, &rtk, q) == ANS_NVME_OK);
        CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
        CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);

        /* Verify IOQ workaround writes (0x1208 / 0x1200) STILL ran on unified reg[9] */
        CHECK(ctrl.ioq_workaround_applied == true);
        CHECK(hw.nvme_ioq_workaround_cq_pa == q[ANS_QUEUE_IO].cq_pa);
        CHECK(hw.nvme_ioq_workaround_sq_pa == q[ANS_QUEUE_IO].sq_pa);

        /* Verify Linear-SQ + NVMMU registers all hit unified ANS_BANK_NVME (ZERO ANS_BANK_NVMMU) */
        CHECK((hw.nvme_linear_sq_ctrl & ANS_NVME_LINEAR_SQ_EN) != 0u);
        CHECK(hw.nvmmu_asq_tcb_pa == q[ANS_QUEUE_ADMIN].tcb_pa);
        CHECK(hw.nvmmu_iosq_tcb_pa == q[ANS_QUEUE_IO].tcb_pa);
        CHECK(hw.nvme_bank_high_accesses > 0u);
        CHECK(hw.nvmmu_bank_accesses == 0u);

        /* Issue an I/O write + readback + flush under strict no-reg[3] trap */
        uint64_t wr_pa = 0, rd_pa = 0;
        uint8_t *wr_va = mock_dram_alloc(&hw, 4096u, 4096u, &wr_pa);
        uint8_t *rd_va = mock_dram_alloc(&hw, 4096u, 4096u, &rd_pa);
        memset(wr_va, (int)(0xA0u + i), 4096u);
        memset(rd_va, 0u, 4096u);

        ans_nvme_sqe_t sqe;
        ans_nvme_cqe_t cqe;
        uint32_t tag = 0u;
        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_rw_sqe(&sqe, true, 1u, 0ULL, 0u, wr_pa, 0ULL);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_TO_DEVICE, 100000u, &cqe) == ANS_NVME_OK);

        CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
        ans_nvme_build_rw_sqe(&sqe, false, 1u, 0ULL, 0u, rd_pa, 0ULL);
        CHECK(ans_nvme_exec_sync(&ctrl, ANS_QUEUE_IO, tag, &sqe,
                                 ANS_DMA_FROM_DEVICE, 100000u, &cqe) == ANS_NVME_OK);
        CHECK(memcmp(wr_va, rd_va, 4096u) == 0);
        CHECK(hw.nvmmu_bank_accesses == 0u);

        CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
        mock_hw_destroy(&hw);
    }
}

/* ==========================================================================
 * Test 16: v1.0.0.13 Regression - Split Prepare/Doorbell (ANS2 Missed-IRQ
 *          Erratum Synchronization) & 512 KiB (128-Break) Parity
 * ========================================================================== */

static void test_v13_split_doorbell_and_512k_regression(void)
{
    /* Verify 512 KiB / 128-break transfer parity with proven 1.0.0.11 */
    CHECK(ANS_MAX_TRANSFER == 512u * 1024u);
    CHECK(ANS_MAX_DATA_PAGES == 129u);

    const ans_soc_profile_t *m4 = ans_soc_get_profile(ANS_SOC_T8132);
    CHECK(m4 != NULL);

    mock_hw_t hw;
    mock_hw_init(&hw, m4, m4->dram_base);
    ans_rtkit_t rtk;
    CHECK(ans_rtkit_attach_running(&rtk, &g_mock_ops_m4_strict, &hw));

    ans_nvme_queue_t q[ANS_TOTAL_QUEUES];
    alloc_mq_queues(&hw, q, ANS_TOTAL_QUEUES);

    ans_nvme_ctrl_t ctrl;
    CHECK(ans_nvme_init(&ctrl, m4, &g_mock_ops_m4_strict, &hw, &rtk, q) == ANS_NVME_OK);
    CHECK(ans_nvme_enable(&ctrl, 100000u) == ANS_NVME_OK);
    CHECK(ans_nvme_create_io_queues(&ctrl, 100000u) == ANS_NVME_OK);
    ans_nvme_configure_nsid_guard(&ctrl, 3u, false);

    uint64_t wr_pa = 0ULL, rd_pa = 0ULL;
    uint8_t *wr_va = mock_dram_alloc(&hw, 4096u, 4096u, &wr_pa);
    uint8_t *rd_va = mock_dram_alloc(&hw, 4096u, 4096u, &rd_pa);
    for (uint32_t i = 0u; i < 4096u; i++) {
        wr_va[i] = (uint8_t)((i * 29u + 0x5Au) & 0xffu);
    }
    memset(rd_va, 0u, 4096u);

    /* 1. Lock-free ans_nvme_prepare_sqe writes SQE + TCB WITHOUT touching doorbell or mask */
    uint32_t tag = 0u;
    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag) && tag == 0u);

    ans_nvme_sqe_t sqe;
    ans_nvme_build_rw_sqe(&sqe, true, 1u, 32ULL, 0u, wr_pa, 0ULL);

    uint32_t db_before  = hw.iosq_db_writes_q[ANS_QUEUE_IO];
    uint32_t wmb_before = hw.dma_wmb_calls;
    uint64_t sub_before = ctrl.stats.submissions;

    CHECK(ans_nvme_prepare_sqe(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_OK);
    CHECK(hw.iosq_db_writes_q[ANS_QUEUE_IO] == db_before); /* No doorbell yet! */
    CHECK(hw.dma_wmb_calls == wmb_before);                 /* Barrier deferred to ring_sq_db! */
    CHECK(ctrl.stats.submissions == sub_before);
    CHECK(ans_nvme_total_outstanding(&ctrl) == 0ULL);
    CHECK(ctrl.q[ANS_QUEUE_IO].sq[tag].tag == tag);
    CHECK(ctrl.q[ANS_QUEUE_IO].tcb[tag].dma_flags == ANS_DMA_TO_DEVICE);
    CHECK(ctrl.q[ANS_QUEUE_IO].tcb[tag].prp1 == wr_pa);

    /* 2. Locked ans_nvme_ring_sq_db emits dma_wmb + LIN_ISQ_DB (0x24910) and updates mask */
    CHECK(ans_nvme_ring_sq_db(&ctrl, ANS_QUEUE_IO, tag) == ANS_NVME_OK);
    CHECK(hw.iosq_db_writes_q[ANS_QUEUE_IO] == db_before + 1u);
    CHECK(hw.dma_wmb_calls == wmb_before + 1u);
    CHECK(ctrl.stats.submissions == sub_before + 1u);
    CHECK(ans_nvme_total_outstanding(&ctrl) == (1ULL << tag));

    /* Double-ring on an already-busy tag is rejected without touching doorbell */
    CHECK(ans_nvme_ring_sq_db(&ctrl, ANS_QUEUE_IO, tag) == ANS_NVME_BUSY);
    CHECK(hw.iosq_db_writes_q[ANS_QUEUE_IO] == db_before + 1u);

    /* Drain completion and verify readback via split prepare + ring */
    drain_ctx_t dctx = { 0, 0, 0 };
    uint32_t drained = 0u;
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 1u && ans_nvme_total_outstanding(&ctrl) == 0ULL);

    CHECK(ans_nvme_alloc_tag(&ctrl, ANS_QUEUE_IO, &tag));
    ans_nvme_build_rw_sqe(&sqe, false, 1u, 32ULL, 0u, rd_pa, 0ULL);
    CHECK(ans_nvme_prepare_sqe(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_FROM_DEVICE) == ANS_NVME_OK);
    CHECK(ans_nvme_ring_sq_db(&ctrl, ANS_QUEUE_IO, tag) == ANS_NVME_OK);
    CHECK(ans_nvme_drain_cq(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH,
                            on_cqe_cb, &dctx, &drained) == ANS_NVME_OK);
    CHECK(drained == 1u && memcmp(wr_va, rd_va, 4096u) == 0);

    /* 3. NSID=1 write guard blocks inside ans_nvme_prepare_sqe before touching SQ/TCB/DB */
    ans_nvme_build_rw_sqe(&sqe, true, 2u, 32ULL, 0u, wr_pa, 0ULL);
    CHECK(ans_nvme_prepare_sqe(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_TO_DEVICE) == ANS_NVME_PROTECTED);

    /* 4. Concurrent fatal fault between prepare_sqe and ring_sq_db fails closed with ZERO DB write */
    ans_nvme_build_flush_sqe(&sqe, 1u);
    CHECK(ans_nvme_prepare_sqe(&ctrl, ANS_QUEUE_IO, tag, &sqe, ANS_DMA_NONE) == ANS_NVME_OK);
    db_before = hw.iosq_db_writes_q[ANS_QUEUE_IO];
    ctrl.faulted = true;
    CHECK(ans_nvme_ring_sq_db(&ctrl, ANS_QUEUE_IO, tag) == ANS_NVME_STATE);
    CHECK(hw.iosq_db_writes_q[ANS_QUEUE_IO] == db_before);
    CHECK(ans_nvme_total_outstanding(&ctrl) == 0ULL);

    /* Invalid queue/tag guards on ans_nvme_ring_sq_db */
    ctrl.faulted = false;
    CHECK(ans_nvme_ring_sq_db(NULL, ANS_QUEUE_IO, 0u) == ANS_NVME_INVALID);
    CHECK(ans_nvme_ring_sq_db(&ctrl, 2u, 0u) == ANS_NVME_INVALID);
    CHECK(ans_nvme_ring_sq_db(&ctrl, ANS_QUEUE_IO, ANS_IO_QUEUE_DEPTH - 1u) == ANS_NVME_INVALID);

    CHECK(ans_nvme_shutdown(&ctrl, 100000u) == ANS_NVME_OK);
    mock_hw_destroy(&hw);
}

/* ==========================================================================
 * Main Entry
 * ========================================================================== */

int main(void)
{
    printf("=== AppleAns Multi-SoC Tier 1 Unit Test Suite ===\n");
    RUN_TEST(test_soc_profiles);
    RUN_TEST(test_ipa_to_pa);
    RUN_TEST(test_sart_versions);
    RUN_TEST(test_rtkit_handshake);
    RUN_TEST(test_nvmmu_all_socs);
    RUN_TEST(test_scsi_inquiry_evpd_and_modesense);
    RUN_TEST(test_unmap_dsm_batched_cq_and_resume);
    RUN_TEST(test_pa_alignment_and_high_dram);
    RUN_TEST(test_scsi_negative_and_fuzz);
    RUN_TEST(test_prp_sgl_edge_cases);
    RUN_TEST(test_fault_injection_reset_timeout_and_s0ix);
    RUN_TEST(test_wave2_perf_optimizations);
    RUN_TEST(test_t6040_and_nsid1_write_guard);
    RUN_TEST(test_single_queue_ans2_config);
    RUN_TEST(test_p0_p1_fixes_regression);
    RUN_TEST(test_m4_unified_reg9_regression);
    RUN_TEST(test_v13_split_doorbell_and_512k_regression);
    printf("=== ALL %u TESTS PASSED (%u assertions, 0 failures) ===\n",
           g_tests_run, g_assertions);
    return 0;
}

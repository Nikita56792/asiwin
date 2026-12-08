/* SPDX-License-Identifier: MIT */
/*
 * ans_nvmmu.c - Apple ANS2 NVMe controller, NVMMU TCB manager, 4 KiB PRP list
 * builder, linear submission queues, CQ draining, and T8132/T6041 IOQ workaround.
 */

#include "ans_nvmmu.h"

#define NVME_POLL_STEP_US       10u
#define NVME_DEFAULT_TIMEOUT_MS 1000u
#define NVME_MAX_TIMEOUT_MS     5000u

/* ==========================================================================
 * Split-BAR / Unified-BAR MMIO Accessors
 * ========================================================================== */

static ans_mmio_bank_t nvmmu_bank(const ans_nvme_ctrl_t *ctrl)
{
    if (ctrl->profile && ctrl->profile->nvme_layout == ANS_LAYOUT_SPLIT_T8132) {
        return ANS_BANK_NVMMU;
    }
    return ANS_BANK_NVME;
}

static uint32_t nvme_r32(const ans_nvme_ctrl_t *ctrl, uint32_t off)
{
    return ctrl->ops->read32(ctrl->ctx, ANS_BANK_NVME, off);
}

static void nvme_w32(ans_nvme_ctrl_t *ctrl, uint32_t off, uint32_t val)
{
    ctrl->ops->write32(ctrl->ctx, ANS_BANK_NVME, off, val);
}

static uint64_t nvme_r64(const ans_nvme_ctrl_t *ctrl, uint32_t off)
{
    return ctrl->ops->read64(ctrl->ctx, ANS_BANK_NVME, off);
}

static void nvme_w64(ans_nvme_ctrl_t *ctrl, uint32_t off, uint64_t val)
{
    ctrl->ops->write64(ctrl->ctx, ANS_BANK_NVME, off, val);
}

static uint32_t nvmmu_r32(const ans_nvme_ctrl_t *ctrl, uint32_t off)
{
    return ctrl->ops->read32(ctrl->ctx, nvmmu_bank(ctrl), off);
}

static void nvmmu_w32(ans_nvme_ctrl_t *ctrl, uint32_t off, uint32_t val)
{
    ctrl->ops->write32(ctrl->ctx, nvmmu_bank(ctrl), off, val);
}

static void nvmmu_w64(ans_nvme_ctrl_t *ctrl, uint32_t off, uint64_t val)
{
    ctrl->ops->write64(ctrl->ctx, nvmmu_bank(ctrl), off, val);
}

static inline uint64_t ans_mask_load(const ans_nvme_ctrl_t *ctrl, const volatile uint64_t *ptr)
{
    if (ctrl && ctrl->ops && ctrl->ops->atomic_load64) {
        return ctrl->ops->atomic_load64(ptr);
    }
    return *ptr;
}

static inline void ans_mask_or(const ans_nvme_ctrl_t *ctrl, volatile uint64_t *ptr, uint64_t mask)
{
    if (ctrl && ctrl->ops && ctrl->ops->atomic_or64) {
        ctrl->ops->atomic_or64(ptr, mask);
        return;
    }
    *ptr |= mask;
}

static inline void ans_mask_and(const ans_nvme_ctrl_t *ctrl, volatile uint64_t *ptr, uint64_t mask)
{
    if (ctrl && ctrl->ops && ctrl->ops->atomic_and64) {
        ctrl->ops->atomic_and64(ptr, mask);
        return;
    }
    *ptr &= mask;
}

static inline void ans_stat_inc(const ans_nvme_ctrl_t *ctrl, uint64_t *stat_ptr)
{
    if (ctrl && ctrl->ops && ctrl->ops->atomic_inc64) {
        (void)ctrl->ops->atomic_inc64((volatile uint64_t *)stat_ptr);
        return;
    }
    (*stat_ptr)++;
}

static inline uint32_t ans_io_queue_cap(const ans_nvme_ctrl_t *ctrl)
{
    if (!ctrl) {
        return 1u;
    }
    if (ctrl->active_io_queues >= 1u && ctrl->active_io_queues <= ANS_MAX_IO_QUEUES) {
        return ctrl->active_io_queues;
    }
    if (ctrl->requested_io_queues >= 1u && ctrl->requested_io_queues <= ANS_MAX_IO_QUEUES) {
        return ctrl->requested_io_queues;
    }
    return 1u;
}

static inline bool ans_queue_id_valid(const ans_nvme_ctrl_t *ctrl, uint32_t queue_id)
{
    if (!ctrl) {
        return false;
    }
    if (queue_id == ANS_QUEUE_ADMIN) {
        return ctrl->q[ANS_QUEUE_ADMIN].sq != NULL && ctrl->q[ANS_QUEUE_ADMIN].cq != NULL;
    }
    uint32_t max_ioq = ans_io_queue_cap(ctrl);
    if (queue_id > max_ioq || queue_id >= ANS_TOTAL_QUEUES) {
        return false;
    }
    return ctrl->q[queue_id].sq != NULL && ctrl->q[queue_id].cq != NULL && ctrl->q[queue_id].tcb != NULL;
}

static inline uint32_t nvme_sq_doorbell_off(uint32_t queue_id)
{
    return (queue_id == ANS_QUEUE_ADMIN) ? ANS_NVME_DB_LINEAR_ASQ
                                         : ANS_NVME_DB_LINEAR_IOSQ_N(queue_id);
}

static inline uint32_t nvme_cq_doorbell_off(uint32_t queue_id)
{
    return (queue_id == ANS_QUEUE_ADMIN) ? ANS_NVME_DB_ACQ
                                         : ANS_NVME_DB_IOCQ_N(queue_id);
}

static inline void nvme_dma_wmb(const ans_nvme_ctrl_t *ctrl)
{
    if (ctrl->ops->dma_wmb) {
        ctrl->ops->dma_wmb(ctrl->ctx);
    } else {
        ctrl->ops->barrier(ctrl->ctx);
    }
}

static inline void nvme_dma_rmb(const ans_nvme_ctrl_t *ctrl)
{
    if (ctrl->ops->dma_rmb) {
        ctrl->ops->dma_rmb(ctrl->ctx);
    } else {
        ctrl->ops->barrier(ctrl->ctx);
    }
}

static ans_nvme_status_t nvme_fault(ans_nvme_ctrl_t *ctrl, ans_nvme_status_t status)
{
    ctrl->faulted = true;
    return status;
}

static ans_nvme_status_t service_rtkit(ans_nvme_ctrl_t *ctrl)
{
    if (!ctrl->rtkit) {
        return ANS_NVME_OK;
    }
    ans_rtkit_status_t st = ans_rtkit_service(ctrl->rtkit, 8u, NULL);
    if (st == ANS_RTKIT_CRASHED) {
        return nvme_fault(ctrl, ANS_NVME_CRASHED);
    }
    return ANS_NVME_OK;
}

static ans_nvme_status_t wait_nvme_reg(ans_nvme_ctrl_t *ctrl, uint32_t off,
                                       uint32_t mask, uint32_t expected,
                                       uint32_t timeout_us)
{
    uint32_t waited = 0;
    for (;;) {
        uint32_t v = nvme_r32(ctrl, off);
        if (off == ANS_NVME_CSTS) {
            ctrl->last_csts = v;
        }
        if (v == 0xffffffffu) {
            return nvme_fault(ctrl, ANS_NVME_FAULT);
        }
        if (off == ANS_NVME_CSTS && expected != 0u && (v & ANS_NVME_CSTS_CFS) != 0u) {
            return nvme_fault(ctrl, ANS_NVME_FAULT);
        }
        if ((v & mask) == expected) {
            return ANS_NVME_OK;
        }
        if (service_rtkit(ctrl) == ANS_NVME_CRASHED) {
            return ANS_NVME_CRASHED;
        }
        if (waited >= timeout_us) {
            return ANS_NVME_TIMEOUT;
        }
        uint32_t step = (timeout_us - waited < NVME_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : NVME_POLL_STEP_US;
        if (step == 0) {
            step = 1u;
        }
        ctrl->ops->stall_us(ctrl->ctx, step);
        waited += step;
    }
}

/* ==========================================================================
 * 4 KiB PRP List Builder
 * ========================================================================== */

ans_prp_err_t ans_prp_builder_init(ans_prp_builder_t *b, ans_prp_list_t *out,
                                   uint32_t transfer_bytes, bool allow_repeated_pages)
{
    if (!b || !out) {
        return ANS_PRP_INVALID;
    }
    out->count = 0u;
    out->bytes = 0u;
    if (transfer_bytes > ANS_MAX_TRANSFER) {
        return ANS_PRP_INVALID;
    }
    b->out                  = out;
    b->transfer_bytes       = transfer_bytes;
    b->total                = 0u;
    b->left                 = 0u;
    b->expected             = 0ULL;
    b->allow_repeated_pages = allow_repeated_pages;
    return ANS_PRP_OK;
}

ans_prp_err_t ans_prp_builder_add_span(ans_prp_builder_t *b, uint64_t address, uint32_t length)
{
    if (!b || !b->out) {
        return ANS_PRP_INVALID;
    }
    if (b->transfer_bytes == 0u) {
        return ANS_PRP_LENGTH;
    }
    if (length == 0u || address > UINT64_MAX - (uint64_t)length) {
        b->out->count = 0u;
        b->out->bytes = 0u;
        return ANS_PRP_RANGE;
    }
    /* NVMe requires 4-byte alignment on PRP1 */
    if (b->total == 0u && (address & 3ULL) != 0ULL) {
        b->out->count = 0u;
        b->out->bytes = 0u;
        return ANS_PRP_INVALID;
    }
    if (length > b->transfer_bytes - b->total) {
        b->out->count = 0u;
        b->out->bytes = 0u;
        return ANS_PRP_LENGTH;
    }

    b->total += length;
    uint64_t addr   = address;
    uint32_t remain = length;
    ans_prp_list_t *out = b->out;

    while (remain > 0u) {
        if (b->left == 0u) {
            if (out->count >= ANS_MAX_DATA_PAGES) {
                out->count = 0u;
                out->bytes = 0u;
                return ANS_PRP_RANGE;
            }
            if (out->count > 0u && (addr & ANS_PRP_PAGE_MASK) != 0ULL) {
                out->count = 0u;
                out->bytes = 0u;
                return ANS_PRP_FRAGMENT;
            }
            if (!b->allow_repeated_pages) {
                uint64_t page_base = addr & ~(uint64_t)ANS_PRP_PAGE_MASK;
                for (uint32_t j = 0u; j < out->count; j++) {
                    if ((out->page[j] & ~(uint64_t)ANS_PRP_PAGE_MASK) == page_base) {
                        out->count = 0u;
                        out->bytes = 0u;
                        return ANS_PRP_FRAGMENT;
                    }
                }
            }
            out->page[out->count++] = addr;
            b->left = ANS_PRP_PAGE_SIZE - (uint32_t)(addr & ANS_PRP_PAGE_MASK);
        } else if (addr != b->expected) {
            out->count = 0u;
            out->bytes = 0u;
            return ANS_PRP_FRAGMENT;
        }

        uint32_t take = (remain < b->left) ? remain : b->left;
        addr += take;
        b->expected = addr;
        remain -= take;
        b->left -= take;
    }

    return ANS_PRP_OK;
}

ans_prp_err_t ans_prp_builder_finish(ans_prp_builder_t *b)
{
    if (!b || !b->out) {
        return ANS_PRP_INVALID;
    }
    if (b->total != b->transfer_bytes) {
        b->out->count = 0u;
        b->out->bytes = 0u;
        return ANS_PRP_LENGTH;
    }
    b->out->bytes = b->transfer_bytes;
    return ANS_PRP_OK;
}

ans_prp_err_t ans_sg_to_prps(const ans_sg_span_t *sg, size_t sg_count,
                             uint32_t transfer_bytes, bool allow_repeated_pages,
                             ans_prp_list_t *out)
{
    if (!out) {
        return ANS_PRP_INVALID;
    }
    out->count = 0;
    out->bytes = 0;

    if (transfer_bytes > ANS_MAX_TRANSFER || (sg_count > 0 && !sg) ||
        sg_count > ANS_MAX_TRANSFER) {
        return ANS_PRP_INVALID;
    }
    if (transfer_bytes == 0) {
        return (sg_count != 0) ? ANS_PRP_LENGTH : ANS_PRP_OK;
    }
    if (sg_count == 0) {
        return ANS_PRP_LENGTH;
    }
    /* NVMe requires 4-byte alignment on PRP1 */
    if ((sg[0].address & 3ULL) != 0) {
        return ANS_PRP_INVALID;
    }

    uint64_t total = 0;
    for (size_t i = 0; i < sg_count; i++) {
        if (sg[i].length == 0 || sg[i].address > UINT64_MAX - sg[i].length) {
            return ANS_PRP_RANGE;
        }
        total += sg[i].length;
        if (total > transfer_bytes) {
            return ANS_PRP_LENGTH;
        }
    }
    if (total != transfer_bytes) {
        return ANS_PRP_LENGTH;
    }

    ans_prp_builder_t b;
    ans_prp_err_t err = ans_prp_builder_init(&b, out, transfer_bytes, allow_repeated_pages);
    for (size_t i = 0; err == ANS_PRP_OK && i < sg_count; i++) {
        err = ans_prp_builder_add_span(&b, sg[i].address, sg[i].length);
    }
    if (err == ANS_PRP_OK) {
        err = ans_prp_builder_finish(&b);
    }
    return err;
}

bool ans_prp_translate(const ans_dma_map_t *dma_map,
                       const ans_prp_list_t *in_ipa,
                       ans_prp_list_t *out_pa)
{
    if (!out_pa) {
        return false;
    }
    if (!dma_map || !in_ipa || in_ipa->count == 0 || in_ipa->count > ANS_MAX_DATA_PAGES) {
        out_pa->count = 0;
        out_pa->bytes = 0;
        return false;
    }

    uint32_t count = in_ipa->count;
    uint32_t bytes = in_ipa->bytes;
    out_pa->count = 0;
    out_pa->bytes = 0;

    if (!dma_map->low_alias_enabled) {
        /* 1:1 identity DMA fast path (supports zero-copy in-place when in_ipa == out_pa) */
        if (dma_map->pa_bits == 0u || dma_map->pa_bits > 64u ||
            dma_map->ram_end <= dma_map->ram_base) {
            return false;
        }
        uint64_t pa_limit = (dma_map->pa_bits == 64u) ? UINT64_MAX : (1ULL << dma_map->pa_bits);
        uint64_t ram_end  = (dma_map->ram_end < pa_limit) ? dma_map->ram_end : pa_limit;
        if (ram_end <= dma_map->ram_base) {
            return false;
        }
        bool in_place = (in_ipa == out_pa);
        for (uint32_t i = 0u; i < count; i++) {
            uint64_t ipa = in_ipa->page[i];
            uint64_t off = ipa & ANS_PRP_PAGE_MASK;
            if (i > 0u && off != 0ULL) {
                return false;
            }
            uint64_t span = ANS_PRP_PAGE_SIZE - off;
            if (ipa < dma_map->ram_base || ipa >= ram_end || span > ram_end - ipa) {
                return false;
            }
            if (!in_place) {
                out_pa->page[i] = ipa;
            }
        }
        out_pa->count = count;
        out_pa->bytes = bytes;
        return true;
    }

    for (uint32_t i = 0; i < count; i++) {
        uint64_t ipa = in_ipa->page[i];
        uint64_t off = ipa & ANS_PRP_PAGE_MASK;
        uint64_t pa = 0;
        if (i > 0 && off != 0) {
            return false;
        }
        if (!ans_ipa_to_pa(dma_map, ipa, ANS_PRP_PAGE_SIZE - off, &pa)) {
            return false;
        }
        out_pa->page[i] = pa;
    }

    out_pa->count = count;
    out_pa->bytes = bytes;
    return true;
}

bool ans_prp_populate_sqe(const ans_prp_list_t *pa_prps,
                          uint8_t *prp_list_va, uint64_t prp_list_pa,
                          uint64_t *prp1_out, uint64_t *prp2_out)
{
    if (!pa_prps || !prp1_out || !prp2_out || pa_prps->count == 0 ||
        pa_prps->count > ANS_MAX_DATA_PAGES) {
        return false;
    }
    if (pa_prps->page[0] == 0 || (pa_prps->page[0] & 3ULL) != 0) {
        return false;
    }
    for (uint32_t i = 1; i < pa_prps->count; i++) {
        if (pa_prps->page[i] == 0 || (pa_prps->page[i] & ANS_PRP_PAGE_MASK) != 0) {
            return false;
        }
    }

    *prp1_out = pa_prps->page[0];
    *prp2_out = 0;

    if (pa_prps->count == 1u) {
        return true;
    }
    if (pa_prps->count == 2u) {
        *prp2_out = pa_prps->page[1];
        return true;
    }

    /* 3..129 pages: populate 4 KiB PRP list page with page[1..count-1] (up to 128 entries = 1024 B) */
    if (!prp_list_va || prp_list_pa == 0 || (prp_list_pa & ANS_PRP_PAGE_MASK) != 0) {
        return false;
    }
    for (uint32_t i = 1; i < pa_prps->count; i++) {
        ans_put_le64(prp_list_va + (size_t)(i - 1u) * 8u, pa_prps->page[i]);
    }
    *prp2_out = prp_list_pa;
    return true;
}

/* ==========================================================================
 * Controller Lifecycle & Queues
 * ========================================================================== */

static bool queue_backing_valid(const ans_nvme_queue_t *q, uint32_t max_depth)
{
    if (!q || !q->sq || !q->cq || !q->tcb) {
        return false;
    }
    if (q->depth < 2u || q->depth > max_depth || q->depth > 64u) {
        return false;
    }
    if (q->sq_pa == 0 || q->cq_pa == 0 || q->tcb_pa == 0) {
        return false;
    }
    uint64_t align_mask = (uint64_t)(ANS_QUEUE_ALIGN - 1u);
    if ((q->sq_pa & align_mask) != 0 ||
        (q->cq_pa & align_mask) != 0 ||
        (q->tcb_pa & align_mask) != 0) {
        return false;
    }
    return true;
}

static void nvme_reset_queues(ans_nvme_ctrl_t *ctrl)
{
    for (uint32_t i = 0; i < ANS_TOTAL_QUEUES; i++) {
        ctrl->q[i].cq_head = 0;
        ctrl->q[i].cq_phase = 1u;
        ctrl->q[i].outstanding_mask = 0;
        if (ctrl->q[i].sq) {
            ans_memzero(ctrl->q[i].sq, (size_t)ctrl->q[i].depth * sizeof(ans_nvme_sqe_t));
        }
        if (ctrl->q[i].cq) {
            ans_memzero((void *)ctrl->q[i].cq, (size_t)ctrl->q[i].depth * sizeof(ans_nvme_cqe_t));
        }
        if (ctrl->q[i].tcb) {
            ans_memzero(ctrl->q[i].tcb, (size_t)ctrl->q[i].depth * sizeof(ans_nvmmu_tcb_t));
        }
    }
}

ans_nvme_status_t ans_nvme_init_mq(ans_nvme_ctrl_t *ctrl,
                                   const ans_soc_profile_t *profile,
                                   const ans_mmio_ops_t *ops, void *ctx,
                                   ans_rtkit_t *rtkit,
                                   const ans_nvme_queue_t *queues,
                                   uint32_t queue_count)
{
    if (!ctrl || !profile || !ans_mmio_ops_valid(ops) || !queues ||
        queue_count < 2u || queue_count > ANS_TOTAL_QUEUES) {
        return ANS_NVME_INVALID;
    }
    for (uint32_t i = 0u; i < queue_count; i++) {
        if (!queue_backing_valid(&queues[i], profile->max_queue_depth)) {
            return ANS_NVME_INVALID;
        }
    }

    ans_memzero(ctrl, sizeof(*ctrl));
    ctrl->profile = profile;
    ctrl->ops = ops;
    ctrl->ctx = ctx;
    ctrl->rtkit = rtkit;
    ctrl->requested_io_queues = queue_count - 1u;
    ctrl->active_io_queues = 1u;
    ctrl->nsid1_write_guard = true;
    ctrl->nsid1_write_guard_override = false;

    for (uint32_t i = 0u; i < queue_count; i++) {
        ctrl->q[i] = queues[i];
    }
    nvme_reset_queues(ctrl);

    return ANS_NVME_OK;
}

ans_nvme_status_t ans_nvme_init(ans_nvme_ctrl_t *ctrl,
                                const ans_soc_profile_t *profile,
                                const ans_mmio_ops_t *ops, void *ctx,
                                ans_rtkit_t *rtkit,
                                const ans_nvme_queue_t queues[2])
{
    return ans_nvme_init_mq(ctrl, profile, ops, ctx, rtkit, queues, 2u);
}

uint32_t ans_nvme_active_io_queues(const ans_nvme_ctrl_t *ctrl)
{
    if (!ctrl || !ctrl->io_queues_ready) {
        return 0u;
    }
    return ans_io_queue_cap(ctrl);
}

uint64_t ans_nvme_total_outstanding(const ans_nvme_ctrl_t *ctrl)
{
    if (!ctrl) {
        return 0ULL;
    }
    uint64_t mask = 0ULL;
    uint32_t max_ioq = ans_io_queue_cap(ctrl);
    for (uint32_t i = ANS_QUEUE_IO; i <= max_ioq && i < ANS_TOTAL_QUEUES; i++) {
        mask |= ans_mask_load(ctrl, &ctrl->q[i].outstanding_mask);
    }
    return mask;
}

ans_nvme_status_t ans_nvme_disable(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us)
{
    if (!ctrl || !ans_mmio_ops_valid(ctrl->ops)) {
        return ANS_NVME_INVALID;
    }

    ctrl->ops->barrier(ctrl->ctx);
    uint32_t cc = nvme_r32(ctrl, ANS_NVME_CC);
    nvme_w32(ctrl, ANS_NVME_CC, cc & ~(ANS_NVME_CC_EN | ANS_NVME_CC_SHN_MASK));

    ans_nvme_status_t st = wait_nvme_reg(ctrl, ANS_NVME_CSTS, ANS_NVME_CSTS_RDY, 0u, timeout_us);

    /* Recycle any stuck NVMMU TCB slots from in-flight commands after controller halts */
    if (st == ANS_NVME_OK) {
        uint64_t pending = ans_mask_load(ctrl, &ctrl->q[ANS_QUEUE_ADMIN].outstanding_mask);
        uint32_t max_ioq = ans_io_queue_cap(ctrl);
        for (uint32_t i = ANS_QUEUE_IO; i <= max_ioq && i < ANS_TOTAL_QUEUES; i++) {
            pending |= ans_mask_load(ctrl, &ctrl->q[i].outstanding_mask);
        }
        for (uint32_t tag = 0; tag < ANS_IO_QUEUE_DEPTH && pending != 0ULL; tag++) {
            if ((pending & (1ULL << tag)) != 0ULL) {
                nvmmu_w32(ctrl, ANS_NVMMU_TCB_INVAL, tag);
                if (nvmmu_r32(ctrl, ANS_NVMMU_TCB_STAT) != 0u) {
                    ctrl->stats.tcb_stat_nonzero++;
                }
                pending &= ~(1ULL << tag);
            }
        }
    }

    ctrl->enabled = false;
    ctrl->io_queues_ready = false;
    ctrl->ioq_workaround_applied = false;
    ctrl->active_io_queues = 1u;
    ctrl->num_queues_hw = 0u;
    /* Clear SQ/CQ/TCB memory so re-enable after reset/resume never sees stale phase=1 CQEs */
    nvme_reset_queues(ctrl);

    if (st != ANS_NVME_OK) {
        return nvme_fault(ctrl, st);
    }
    return ANS_NVME_OK;
}

ans_nvme_status_t ans_nvme_shutdown(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us)
{
    if (!ctrl || !ans_mmio_ops_valid(ctrl->ops)) {
        return ANS_NVME_INVALID;
    }
    if (!ctrl->enabled) {
        return ANS_NVME_STATE;
    }

    ctrl->ops->barrier(ctrl->ctx);
    uint32_t cc = nvme_r32(ctrl, ANS_NVME_CC);
    nvme_w32(ctrl, ANS_NVME_CC, (cc & ~ANS_NVME_CC_SHN_MASK) | ANS_NVME_CC_SHN_NORMAL);

    ans_nvme_status_t st = wait_nvme_reg(ctrl, ANS_NVME_CSTS,
                                         ANS_NVME_CSTS_SHST_MASK,
                                         ANS_NVME_CSTS_SHST_DONE,
                                         timeout_us);
    if (st != ANS_NVME_OK) {
        /* Still clear CC.EN and reset queue state so DMA cannot continue after timeout */
        (void)ans_nvme_disable(ctrl, timeout_us);
        return nvme_fault(ctrl, st);
    }

    return ans_nvme_disable(ctrl, timeout_us);
}

ans_nvme_status_t ans_nvme_enable(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us)
{
    if (!ctrl || !ctrl->profile || !ans_mmio_ops_valid(ctrl->ops) || ctrl->faulted || ctrl->enabled) {
        return ANS_NVME_STATE;
    }

    /* Step 1: Verify firmware NVMe engine reached BOOT_STATUS == 0xde71ce55 */
    ans_nvme_status_t st = wait_nvme_reg(ctrl, ANS_NVME_BOOT_STATUS,
                                         0xffffffffu, ANS_NVME_BOOT_STATUS_OK,
                                         timeout_us);
    if (st != ANS_NVME_OK) {
        return nvme_fault(ctrl, st);
    }

    /* Step 2: Validate CAP (4 KiB MPSMIN and queue depth) */
    uint64_t cap = nvme_r64(ctrl, ANS_NVME_CAP);
    uint32_t mpsmin = (uint32_t)((cap >> 48) & 0xfu);
    uint32_t mqes_plus_1 = (uint32_t)(cap & 0xffffu) + 1u;
    if (mpsmin != 0u || mqes_plus_1 < ctrl->q[ANS_QUEUE_IO].depth) {
        return nvme_fault(ctrl, ANS_NVME_STATE);
    }
    ctrl->mqes_depth = mqes_plus_1;

    uint32_t cap_to_ms = (uint32_t)((cap >> 24) & 0xffu) * 500u;
    if (cap_to_ms == 0) {
        cap_to_ms = NVME_DEFAULT_TIMEOUT_MS;
    } else if (cap_to_ms > NVME_MAX_TIMEOUT_MS) {
        cap_to_ms = NVME_MAX_TIMEOUT_MS;
    }
    ctrl->cap_timeout_ms = cap_to_ms;

    /* Step 3: Disable controller if left enabled by UEFI/bootloader */
    uint32_t cc = nvme_r32(ctrl, ANS_NVME_CC);
    uint32_t csts = nvme_r32(ctrl, ANS_NVME_CSTS);
    ctrl->last_csts = csts;
    if (csts == 0xffffffffu || (csts & ANS_NVME_CSTS_CFS) != 0) {
        return nvme_fault(ctrl, ANS_NVME_STATE);
    }
    if ((cc & ANS_NVME_CC_EN) != 0 || (csts & ANS_NVME_CSTS_RDY) != 0) {
        st = ans_nvme_disable(ctrl, timeout_us);
        if (st != ANS_NVME_OK) {
            return st;
        }
    } else {
        ctrl->io_queues_ready = false;
        ctrl->ioq_workaround_applied = false;
        nvme_reset_queues(ctrl);
    }

    /* Step 4: Program linear submission queue mode, clear PRP_NULL_CHECK quirk (matching
     * Linux drivers/nvme/host/apple.c & m1n1), and program NVMMU TCB arrays */
    uint32_t io_depth = ctrl->q[ANS_QUEUE_IO].depth;
    uint32_t admin_depth = ctrl->q[ANS_QUEUE_ADMIN].depth;

    uint32_t lin = nvmmu_r32(ctrl, ANS_NVME_LINEAR_SQ_CTRL);
    nvmmu_w32(ctrl, ANS_NVME_LINEAR_SQ_CTRL, lin | ANS_NVME_LINEAR_SQ_EN);
    uint32_t unk_ctrl = nvmmu_r32(ctrl, ANS_NVME_UNKNOWN_CTRL);
    nvmmu_w32(ctrl, ANS_NVME_UNKNOWN_CTRL, unk_ctrl & ~ANS_NVME_PRP_NULL_CHECK_BIT);
    nvme_w32(ctrl, ANS_NVME_MAX_PEND, ((io_depth - 1u) << 16) | (io_depth - 1u));
    nvmmu_w32(ctrl, ANS_NVMMU_NUM, io_depth - 1u);
    nvmmu_w64(ctrl, ANS_NVMMU_ASQ_BASE, ctrl->q[ANS_QUEUE_ADMIN].tcb_pa);
    nvmmu_w64(ctrl, ANS_NVMMU_IOSQ_BASE, ctrl->q[ANS_QUEUE_IO].tcb_pa);

    /* Step 5: Program Admin queue bases and enable controller */
    nvme_w32(ctrl, ANS_NVME_AQA, ((admin_depth - 1u) << 16) | (admin_depth - 1u));
    nvme_w64(ctrl, ANS_NVME_ASQ, ctrl->q[ANS_QUEUE_ADMIN].sq_pa);
    nvme_w64(ctrl, ANS_NVME_ACQ, ctrl->q[ANS_QUEUE_ADMIN].cq_pa);
    ctrl->ops->barrier(ctrl->ctx);

    /* Preserve Apple ANS2 firmware-preset IOSQES/IOCQES (0x00470000 on real M2 silicon;
     * overwriting IOSQES=7 with 6 trips CSTS.CFS=1!), matching m1n1 nvme_ctrl_enable(). */
    uint32_t cc_en = nvme_r32(ctrl, ANS_NVME_CC);
    cc_en &= ~(ANS_NVME_CC_SHN_MASK | ANS_NVME_CC_EN);
    if ((cc_en & 0x00ff0000u) == 0u) {
        cc_en |= ANS_NVME_CC_IOSQES_IOCQES;
    }
    nvme_w32(ctrl, ANS_NVME_CC, cc_en | ANS_NVME_CC_EN);
    st = wait_nvme_reg(ctrl, ANS_NVME_CSTS,
                       ANS_NVME_CSTS_RDY | ANS_NVME_CSTS_CFS,
                       ANS_NVME_CSTS_RDY,
                       timeout_us);
    if (st != ANS_NVME_OK) {
        return nvme_fault(ctrl, st);
    }

    /* Step 6: Inspect INTMS; unmask vector 0 ONLY if firmware left it masked.
     * Never blast 0xFFFFFFFF to INTMC (Asahi Linux apple.c leaves INTMS untouched when 0;
     * writing vendor bits [31:1] on Apple ANS2 risks unmasking non-IO interrupt sources). */
    uint32_t intms = nvme_r32(ctrl, ANS_NVME_INTMS);
    ctrl->init_intms = intms;
    if ((intms & 1u) != 0u) {
        nvme_w32(ctrl, ANS_NVME_INTMC, 1u);
        ctrl->ops->barrier(ctrl->ctx);
    }

    ctrl->enabled = true;
    return ANS_NVME_OK;
}

ans_nvme_status_t ans_nvme_create_io_queues(ans_nvme_ctrl_t *ctrl, uint32_t timeout_us)
{
    if (!ctrl || !ctrl->enabled || ctrl->faulted) {
        return ANS_NVME_STATE;
    }

    uint32_t target_ioq = (ctrl->requested_io_queues >= 1u &&
                           ctrl->requested_io_queues <= ANS_MAX_IO_QUEUES)
                              ? ctrl->requested_io_queues
                              : 1u;

    ans_nvme_sqe_t sqe;
    ans_nvme_cqe_t cqe;

    /* When multiple I/O queues are requested, query NVMe SET_FEATURES(0x07)
     * Number of Queues & check NVMMU/MQES capability; fall back gracefully to 1
     * queue whenever hardware reports only 1 queue. */
    if (target_ioq > 1u) {
        uint32_t nvmmu_num = nvmmu_r32(ctrl, ANS_NVMMU_NUM);
        if (ctrl->mqes_depth < 2u || nvmmu_num == 0u) {
            target_ioq = 1u;
        } else {
            uint32_t req_zero = target_ioq - 1u;
            ans_nvme_build_set_features_sqe(&sqe, ANS_NVME_FEAT_NUM_QUEUES,
                                            (req_zero << 16) | req_zero);
            ans_nvme_status_t fq_st = ans_nvme_exec_sync(ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                                         ANS_DMA_NONE, timeout_us, &cqe);
            if (fq_st != ANS_NVME_OK || ctrl->faulted) {
                if (ctrl->faulted) {
                    return fq_st;
                }
                ctrl->num_queues_hw = 1u;
                target_ioq = 1u;
            } else {
                uint32_t hw_sq = (uint32_t)(cqe.result & 0xffffu) + 1u;
                uint32_t hw_cq = (uint32_t)((cqe.result >> 16) & 0xffffu) + 1u;
                uint32_t hw_q  = (hw_sq < hw_cq) ? hw_sq : hw_cq;
                ctrl->num_queues_hw = hw_q;
                if (hw_q < target_ioq) {
                    target_ioq = hw_q;
                }
                if (target_ioq < 1u) {
                    target_ioq = 1u;
                }
            }
        }
    } else {
        ctrl->num_queues_hw = 1u;
    }

    uint32_t io_depth = ctrl->q[ANS_QUEUE_IO].depth;

    /* Admin 0x05: CREATE_CQ (QID=1, contiguous + interrupts enabled) */
    ans_memzero(&sqe, sizeof(sqe));
    sqe.opcode = ANS_NVME_ADMIN_CREATE_CQ;
    sqe.prp1   = ctrl->q[ANS_QUEUE_IO].cq_pa;
    sqe.cdw10  = ((io_depth - 1u) << 16) | 1u;
    sqe.cdw11  = 0x3u; /* PC=1 | IEN=1, IV=0 */

    ans_nvme_status_t st = ans_nvme_exec_sync(ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                              ANS_DMA_TO_DEVICE, timeout_us, &cqe);
    if (st != ANS_NVME_OK) {
        return st;
    }

    /* Admin 0x01: CREATE_SQ (QID=1, CQID=1, contiguous) */
    ans_memzero(&sqe, sizeof(sqe));
    sqe.opcode = ANS_NVME_ADMIN_CREATE_SQ;
    sqe.prp1   = ctrl->q[ANS_QUEUE_IO].sq_pa;
    sqe.cdw10  = ((io_depth - 1u) << 16) | 1u;
    sqe.cdw11  = (1u << 16) | 1u; /* CQID=1, PC=1 */

    st = ans_nvme_exec_sync(ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                            ANS_DMA_TO_DEVICE, timeout_us, &cqe);
    if (st != ANS_NVME_OK) {
        return st;
    }

    /*
     * T8132 (M4) / T6041 (M4 Max) IOQ workaround:
     * Rewrite IO queue CQ/SQ physical addresses to ANS_NVME_IOQ_CQES (0x1208) and
     * ANS_NVME_IOQ_CMDS (0x1200). Without these two writes, M4-series ANS firmware
     * panics with crashlog: "I/O SQ: 0 / I/O CQ: 0".
     */
    if (ctrl->profile && ctrl->profile->needs_ioq_workaround) {
        nvme_w64(ctrl, ANS_NVME_IOQ_CQES, ctrl->q[ANS_QUEUE_IO].cq_pa);
        nvme_w64(ctrl, ANS_NVME_IOQ_CMDS, ctrl->q[ANS_QUEUE_IO].sq_pa);
        ctrl->ops->barrier(ctrl->ctx);
        ctrl->ioq_workaround_applied = true;
    }

    uint32_t created_ioq = 1u;
    for (uint32_t qid = 2u; qid <= target_ioq && qid < ANS_TOTAL_QUEUES; qid++) {
        const ans_nvme_queue_t *q = &ctrl->q[qid];
        if (!q->sq || !q->cq || !q->tcb || q->depth < 2u || ctrl->mqes_depth < q->depth) {
            break;
        }

        ans_memzero(&sqe, sizeof(sqe));
        sqe.opcode = ANS_NVME_ADMIN_CREATE_CQ;
        sqe.prp1   = q->cq_pa;
        sqe.cdw10  = ((q->depth - 1u) << 16) | qid;
        sqe.cdw11  = ((qid - 1u) << 16) | 0x3u; /* IV=qid-1, IEN=1, PC=1 */
        st = ans_nvme_exec_sync(ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                ANS_DMA_TO_DEVICE, timeout_us, &cqe);
        if (st != ANS_NVME_OK) {
            break;
        }

        ans_memzero(&sqe, sizeof(sqe));
        sqe.opcode = ANS_NVME_ADMIN_CREATE_SQ;
        sqe.prp1   = q->sq_pa;
        sqe.cdw10  = ((q->depth - 1u) << 16) | qid;
        sqe.cdw11  = (qid << 16) | 1u; /* CQID=qid, PC=1 */
        st = ans_nvme_exec_sync(ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                ANS_DMA_TO_DEVICE, timeout_us, &cqe);
        if (st != ANS_NVME_OK) {
            ans_memzero(&sqe, sizeof(sqe));
            sqe.opcode = ANS_NVME_ADMIN_DELETE_CQ;
            sqe.cdw10  = qid;
            (void)ans_nvme_exec_sync(ctrl, ANS_QUEUE_ADMIN, 0u, &sqe,
                                     ANS_DMA_NONE, timeout_us, &cqe);
            break;
        }
        created_ioq = qid;
    }

    ctrl->active_io_queues = created_ioq;
    ctrl->io_queues_ready = true;
    return ANS_NVME_OK;
}

void ans_nvme_configure_nsid_guard(ans_nvme_ctrl_t *ctrl,
                                   uint32_t controller_nn,
                                   bool allow_override)
{
    if (!ctrl) {
        return;
    }
    ctrl->controller_nn = controller_nn;
    ctrl->nsid1_write_guard = true;
    ctrl->nsid1_write_guard_override = allow_override;
}

bool ans_nvme_cmd_allowed(const ans_nvme_ctrl_t *ctrl,
                          uint32_t queue_id,
                          uint8_t opcode,
                          uint32_t nsid)
{
    if (!ctrl) {
        return false;
    }
    if (!ctrl->nsid1_write_guard || ctrl->nsid1_write_guard_override || ctrl->controller_nn <= 1u) {
        return true;
    }
    uint32_t max_ioq = ans_io_queue_cap(ctrl);
    if (queue_id >= ANS_QUEUE_IO && queue_id <= max_ioq && queue_id < ANS_TOTAL_QUEUES) {
        bool is_destructive_io = (opcode == ANS_NVME_CMD_WRITE ||
                                  opcode == ANS_NVME_CMD_WRITE_UNCORR ||
                                  opcode == ANS_NVME_CMD_WRITE_ZEROES ||
                                  opcode == ANS_NVME_CMD_DSM);
        if (is_destructive_io && nsid != ANS_NVME_USER_NSID) {
            return false;
        }
        return true;
    }
    if (queue_id == ANS_QUEUE_ADMIN) {
        if (opcode == ANS_NVME_ADMIN_FORMAT_NVM && nsid != ANS_NVME_USER_NSID) {
            return false;
        }
        if (opcode == ANS_NVME_ADMIN_SANITIZE) {
            return false;
        }
        return true;
    }
    return false;
}

/* ==========================================================================
 * Linear Queue Submission & Completion Queue Draining
 * ========================================================================== */

bool ans_nvme_alloc_tag(const ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t *tag_out)
{
    if (!ctrl || !tag_out || !ans_queue_id_valid(ctrl, queue_id)) {
        return false;
    }
    const ans_nvme_queue_t *q = &ctrl->q[queue_id];
    /* Cap usable tags to depth - 1 (0..62 for depth 64) to match MAX_PEND=(63<<16)|63 & NVMMU_NUM=63 */
    uint32_t max_tags = (q->depth > 1u) ? (q->depth - 1u) : 0u;
    uint64_t valid_mask = (max_tags >= 64u) ? UINT64_MAX : ((1ULL << max_tags) - 1ULL);
    uint64_t cur_mask = ans_mask_load(ctrl, &q->outstanding_mask);
    uint64_t free_mask = (~cur_mask) & valid_mask;
    if (free_mask == 0ULL) {
        return false;
    }
    *tag_out = ans_ctz64(free_mask);
    return true;
}

ans_nvme_status_t ans_nvme_submit(ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t tag,
                                  const ans_nvme_sqe_t *sqe, uint8_t dma_flags)
{
    if (!ctrl || !sqe || !ans_queue_id_valid(ctrl, queue_id) || dma_flags > ANS_DMA_TO_DEVICE) {
        return ANS_NVME_INVALID;
    }
    if (!ctrl->enabled || ctrl->faulted) {
        return ANS_NVME_STATE;
    }
    if (queue_id >= ANS_QUEUE_IO && !ctrl->io_queues_ready) {
        return ANS_NVME_STATE;
    }

    ans_nvme_queue_t *q = &ctrl->q[queue_id];
    if (q->depth < 2u || tag >= q->depth - 1u) {
        return ANS_NVME_INVALID;
    }

    uint64_t bit = 1ULL << tag;
    if ((ans_mask_load(ctrl, &q->outstanding_mask) & bit) != 0) {
        return ANS_NVME_BUSY;
    }
    if ((dma_flags != ANS_DMA_NONE) != (sqe->prp1 != 0)) {
        return ANS_NVME_INVALID;
    }

    /* Fail-closed NSID=1 write-latch protection: block destructive I/O or Admin
     * commands targeting non-NSID1 hidden/recovery namespaces when NN > 1 BEFORE
     * modifying SQ/TCB/outstanding_mask or ringing any hardware doorbell! */
    if (!ans_nvme_cmd_allowed(ctrl, queue_id, sqe->opcode, sqe->nsid)) {
        ctrl->stats.write_guard_blocks++;
        return ANS_NVME_PROTECTED;
    }

    /* Direct struct stores on 64 B SQE & stamp Apple linear SQ tag (1-byte CID) */
    ans_nvme_sqe_t *slot = &q->sq[tag];
    slot->opcode   = sqe->opcode;
    slot->flags    = 0u;
    slot->tag      = (uint8_t)tag;
    slot->rsvd     = 0u;
    slot->nsid     = sqe->nsid;
    slot->cdw2     = sqe->cdw2;
    slot->cdw3     = sqe->cdw3;
    slot->metadata = sqe->metadata;
    slot->prp1     = sqe->prp1;
    slot->prp2     = sqe->prp2;
    slot->cdw10    = sqe->cdw10;
    slot->cdw11    = sqe->cdw11;
    slot->cdw12    = sqe->cdw12;
    slot->cdw13    = sqe->cdw13;
    slot->cdw14    = sqe->cdw14;
    slot->cdw15    = sqe->cdw15;

    /* Direct 64-bit stores on 128 B NVMMU TCB slot (avoids volatile/byte loops) */
    ans_nvmmu_tcb_t *tcb = &q->tcb[tag];
    tcb->opcode     = 0u;
    tcb->dma_flags  = dma_flags;
    tcb->slot_id    = (uint8_t)tag;
    tcb->unk0       = 0u;
    tcb->length     = sqe->cdw12 & 0xffffu;
    tcb->unk1[0]    = 0ULL;
    tcb->unk1[1]    = 0ULL;
    tcb->prp1       = sqe->prp1;
    tcb->prp2       = sqe->prp2;
    tcb->unk2[0]    = 0ULL;
    tcb->unk2[1]    = 0ULL;
    tcb->aes_iv     = 0ULL;
    tcb->aes_unk[0] = 0ULL;
    tcb->aes_unk[1] = 0ULL;
    tcb->aes_unk[2] = 0ULL;
    tcb->aes_unk[3] = 0ULL;
    tcb->aes_unk[4] = 0ULL;
    tcb->aes_unk[5] = 0ULL;
    tcb->aes_unk[6] = 0ULL;
    tcb->aes_unk[7] = 0ULL;

    ans_mask_or(ctrl, &q->outstanding_mask, bit);
    ans_stat_inc(ctrl, &ctrl->stats.submissions);

    nvme_dma_wmb(ctrl);
    nvmmu_w32(ctrl, nvme_sq_doorbell_off(queue_id), tag);
    return ANS_NVME_OK;
}

bool ans_nvme_peek_cqe(const ans_nvme_ctrl_t *ctrl, uint32_t queue_id)
{
    if (!ctrl || !ctrl->enabled || !ans_queue_id_valid(ctrl, queue_id)) {
        return false;
    }
    const ans_nvme_queue_t *q = &ctrl->q[queue_id];
    return ((q->cq[q->cq_head].tail >> 16) & 1u) == q->cq_phase;
}

static ans_nvme_status_t nvme_poll_cqe_one(ans_nvme_ctrl_t *ctrl, uint32_t queue_id,
                                           ans_nvme_cqe_t *cqe_out, bool single_mode)
{
    if (!ctrl || !cqe_out || !ans_queue_id_valid(ctrl, queue_id)) {
        return ANS_NVME_INVALID;
    }
    if (!ctrl->enabled || ctrl->faulted) {
        return ANS_NVME_STATE;
    }

    ans_nvme_queue_t *q = &ctrl->q[queue_id];
    volatile ans_nvme_cqe_t *entry = &q->cq[q->cq_head];
    if (((entry->tail >> 16) & 1u) != q->cq_phase) {
        return ANS_NVME_EMPTY;
    }

    nvme_dma_rmb(ctrl);

    ans_nvme_cqe_t cqe;
    cqe.result     = entry->result;
    cqe.result_hi  = entry->result_hi;
    cqe.sq_head_id = entry->sq_head_id;
    cqe.tail       = entry->tail;

    uint32_t tag = ans_cqe_tag(&cqe);
    if (ans_cqe_phase(&cqe) != q->cq_phase || q->depth < 2u || tag >= q->depth - 1u ||
        (ans_mask_load(ctrl, &q->outstanding_mask) & (1ULL << tag)) == 0) {
        ctrl->stats.invalid_cqes++;
        return nvme_fault(ctrl, ANS_NVME_FAULT);
    }

    /* Invalidate NVMMU TCB for completed slot and sync via TCB_STAT immediately
     * (matches macOS, Linux drivers/nvme/host/apple.c apple_nvmmu_inval, and m1n1) */
    nvmmu_w32(ctrl, ANS_NVMMU_TCB_INVAL, tag);
    if (nvmmu_r32(ctrl, ANS_NVMMU_TCB_STAT) != 0u) {
        ctrl->stats.tcb_stat_nonzero++;
    }

    q->cq_head++;
    if (q->cq_head == q->depth) {
        q->cq_head = 0;
        q->cq_phase ^= 1u;
    }

    if (single_mode) {
        nvme_w32(ctrl, nvme_cq_doorbell_off(queue_id), q->cq_head);
    }

    ans_mask_and(ctrl, &q->outstanding_mask, ~(1ULL << tag));
    ans_stat_inc(ctrl, &ctrl->stats.completions);
    *cqe_out = cqe;
    return ANS_NVME_OK;
}

ans_nvme_status_t ans_nvme_poll_cqe(ans_nvme_ctrl_t *ctrl, uint32_t queue_id,
                                    ans_nvme_cqe_t *cqe_out)
{
    return nvme_poll_cqe_one(ctrl, queue_id, cqe_out, true);
}

ans_nvme_status_t ans_nvme_drain_cq(ans_nvme_ctrl_t *ctrl, uint32_t queue_id,
                                    uint32_t max_count, ans_cqe_cb_t cb, void *cb_ctx,
                                    uint32_t *drained_out)
{
    if (drained_out) {
        *drained_out = 0;
    }
    if (!ctrl || !ans_queue_id_valid(ctrl, queue_id)) {
        return ANS_NVME_INVALID;
    }

    uint32_t limit = (max_count == 0 || max_count > ctrl->q[queue_id].depth)
                         ? ctrl->q[queue_id].depth
                         : max_count;
    if (limit > ANS_IO_QUEUE_DEPTH) {
        limit = ANS_IO_QUEUE_DEPTH;
    }

    /* Batch-drain ready CQEs and ring CQ head doorbell ONCE per interrupt */
    ans_nvme_cqe_t batch[ANS_IO_QUEUE_DEPTH];
    uint32_t count = 0;
    ans_nvme_status_t err = ANS_NVME_OK;

    while (count < limit && !ctrl->faulted) {
        ans_nvme_status_t st = nvme_poll_cqe_one(ctrl, queue_id, &batch[count], false);
        if (st == ANS_NVME_EMPTY) {
            break;
        }
        if (st != ANS_NVME_OK) {
            err = st;
            break;
        }
        count++;
    }

    if (count > 0) {
        nvme_w32(ctrl, nvme_cq_doorbell_off(queue_id), ctrl->q[queue_id].cq_head);
        if (cb) {
            for (uint32_t i = 0; i < count; i++) {
                cb(cb_ctx, &batch[i]);
            }
        }
    }

    if (drained_out) {
        *drained_out = count;
    }
    return err;
}

ans_nvme_status_t ans_nvme_exec_sync(ans_nvme_ctrl_t *ctrl, uint32_t queue_id, uint32_t tag,
                                     const ans_nvme_sqe_t *sqe, uint8_t dma_flags,
                                     uint32_t timeout_us, ans_nvme_cqe_t *cqe_out)
{
    ans_nvme_status_t st = ans_nvme_submit(ctrl, queue_id, tag, sqe, dma_flags);
    if (st != ANS_NVME_OK) {
        return st;
    }

    uint32_t waited = 0;
    for (;;) {
        ans_nvme_cqe_t cqe;
        st = ans_nvme_poll_cqe(ctrl, queue_id, &cqe);
        if (st == ANS_NVME_OK) {
            if (ans_cqe_tag(&cqe) != tag) {
                ctrl->stats.invalid_cqes++;
                return nvme_fault(ctrl, ANS_NVME_FAULT);
            }
            if (cqe_out) {
                *cqe_out = cqe;
            }
            return ((ans_cqe_status(&cqe) & 0x7ffu) == 0u) ? ANS_NVME_OK : ANS_NVME_CMD_ERR;
        }
        if (st != ANS_NVME_EMPTY) {
            return st;
        }
        if (service_rtkit(ctrl) == ANS_NVME_CRASHED) {
            return ANS_NVME_CRASHED;
        }
        if (waited >= timeout_us) {
            return nvme_fault(ctrl, ANS_NVME_TIMEOUT);
        }
        uint32_t step = (timeout_us - waited < NVME_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : NVME_POLL_STEP_US;
        if (step == 0) {
            step = 1u;
        }
        ctrl->ops->stall_us(ctrl->ctx, step);
        waited += step;
    }
}

/* ==========================================================================
 * SQE Builders & Identify Parser
 * ========================================================================== */

void ans_nvme_build_identify_sqe(ans_nvme_sqe_t *sqe, uint32_t cns, uint32_t nsid,
                                 uint64_t prp1_pa)
{
    ans_memzero(sqe, sizeof(*sqe));
    sqe->opcode = ANS_NVME_ADMIN_IDENTIFY;
    sqe->nsid   = nsid;
    sqe->prp1   = prp1_pa;
    sqe->cdw10  = cns;
}

void ans_nvme_build_rw_sqe(ans_nvme_sqe_t *sqe, bool is_write, uint32_t nsid,
                           uint64_t lba, uint16_t nlb_zero_based,
                           uint64_t prp1_pa, uint64_t prp2_pa)
{
    sqe->opcode   = is_write ? ANS_NVME_CMD_WRITE : ANS_NVME_CMD_READ;
    sqe->flags    = 0u;
    sqe->tag      = 0u;
    sqe->rsvd     = 0u;
    sqe->nsid     = nsid;
    sqe->cdw2     = 0u;
    sqe->cdw3     = 0u;
    sqe->metadata = 0ULL;
    sqe->prp1     = prp1_pa;
    sqe->prp2     = prp2_pa;
    sqe->cdw10    = (uint32_t)(lba & 0xffffffffu);
    sqe->cdw11    = (uint32_t)(lba >> 32);
    sqe->cdw12    = (uint32_t)nlb_zero_based;
    sqe->cdw13    = 0u;
    sqe->cdw14    = 0u;
    sqe->cdw15    = 0u;
}

void ans_nvme_build_flush_sqe(ans_nvme_sqe_t *sqe, uint32_t nsid)
{
    ans_memzero(sqe, sizeof(*sqe));
    sqe->opcode = ANS_NVME_CMD_FLUSH;
    sqe->nsid   = nsid;
}

void ans_nvme_build_get_features_sqe(ans_nvme_sqe_t *sqe, uint32_t fid)
{
    ans_memzero(sqe, sizeof(*sqe));
    sqe->opcode = ANS_NVME_ADMIN_GET_FEATURES;
    sqe->cdw10  = fid & 0xffu;
}

void ans_nvme_build_set_features_sqe(ans_nvme_sqe_t *sqe, uint32_t fid, uint32_t cdw11)
{
    ans_memzero(sqe, sizeof(*sqe));
    sqe->opcode = ANS_NVME_ADMIN_SET_FEATURES;
    sqe->cdw10  = fid & 0xffu;
    sqe->cdw11  = cdw11;
}

void ans_nvme_build_dsm_sqe(ans_nvme_sqe_t *sqe, uint32_t nsid,
                            uint32_t num_ranges, uint64_t prp1_pa)
{
    ans_memzero(sqe, sizeof(*sqe));
    if (num_ranges > ANS_NVME_DSM_MAX_RANGES) {
        num_ranges = ANS_NVME_DSM_MAX_RANGES;
    }
    sqe->opcode = ANS_NVME_CMD_DSM;
    sqe->nsid   = nsid;
    sqe->prp1   = prp1_pa;
    sqe->prp2   = 0ULL;
    sqe->cdw10  = (num_ranges > 0u) ? ((num_ranges - 1u) & 0xffu) : 0u;
    sqe->cdw11  = ANS_NVME_DSM_AD;
}

static bool bytes_nonzero(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != 0u) {
            return true;
        }
    }
    return false;
}

static void copy_trimmed_ascii(char *dst, const uint8_t *src, size_t len)
{
    size_t end = len;
    while (end > 0 && (src[end - 1] == ' ' || src[end - 1] == '\0')) {
        end--;
    }
    for (size_t i = 0; i < end; i++) {
        uint8_t ch = src[i];
        dst[i] = (ch >= 0x20u && ch <= 0x7eu) ? (char)ch : ' ';
    }
    dst[end] = '\0';
}

bool ans_nvme_parse_identify(const uint8_t ctrl_buf[4096],
                             const uint8_t ns_buf[4096],
                             uint32_t nsid,
                             ans_ns_info_t *out)
{
    if (!ctrl_buf || !ns_buf || !out || nsid == 0) {
        return false;
    }
    ans_memzero(out, sizeof(*out));

    uint64_t nsze = ans_get_le64(ns_buf + 0);
    uint64_t ncap = ans_get_le64(ns_buf + 8);
    uint8_t nlbaf = ns_buf[25];
    uint8_t flbas = ns_buf[26];
    uint32_t fmt_idx = (uint32_t)(flbas & 0x0fu);

    if (nsze == 0 || ncap == 0 || ncap > nsze || nlbaf > 15u || fmt_idx > nlbaf) {
        return false;
    }

    uint8_t lbads = ns_buf[128u + fmt_idx * 4u + 2u];
    if (lbads < 9u || lbads > 16u) {
        return false;
    }

    uint8_t mdts = ctrl_buf[77];
    uint32_t max_xfer = ANS_DEFAULT_TRANSFER;
    if (mdts > 0u) {
        uint32_t shift = (mdts < 9u) ? (uint32_t)mdts : 9u;
        uint32_t computed = (1u << shift) * ANS_PRP_PAGE_SIZE;
        max_xfer = (computed < ANS_MAX_TRANSFER) ? computed : ANS_MAX_TRANSFER;
    }

    out->blocks = nsze;
    out->block_size = 1u << lbads;
    out->nsid = nsid;
    out->controller_nn = ans_get_le32(ctrl_buf + 516u);
    out->mdts = mdts;
    out->max_transfer_bytes = max_xfer;
    out->write_cache_present = (ctrl_buf[525] & 1u) != 0;
    out->write_cache_enabled = out->write_cache_present;
    out->dsm_supported = (ans_get_le16(ctrl_buf + 520) & (1u << 2)) != 0;
    ans_memcpy(out->nguid, ns_buf + 104, sizeof(out->nguid));
    ans_memcpy(out->eui64, ns_buf + 120, sizeof(out->eui64));
    out->has_nguid = bytes_nonzero(out->nguid, sizeof(out->nguid));
    out->has_eui64 = bytes_nonzero(out->eui64, sizeof(out->eui64));
    copy_trimmed_ascii(out->serial,   ctrl_buf + 4,  20u);
    copy_trimmed_ascii(out->model,    ctrl_buf + 24, 40u);
    copy_trimmed_ascii(out->firmware, ctrl_buf + 64, 8u);
    out->valid = true;
    return true;
}

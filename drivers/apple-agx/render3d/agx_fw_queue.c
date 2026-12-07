/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Multi-Generation 3D Firmware Command Queue, Stamp/Fence Tracker,
 * gfx-asc Doorbell Transport & TDR (Timeout Detection and Recovery) State Machine
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#include "agx_fw_queue.h"

static void agx_fw_zero_mem(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void agx_fw_copy_mem(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static void agx_put_le32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void agx_put_le64(uint8_t *dst, uint64_t v) {
    agx_put_le32(dst, (uint32_t)(v & 0xFFFFFFFFULL));
    agx_put_le32(dst + 4u, (uint32_t)((v >> 32u) & 0xFFFFFFFFULL));
}

static bool agx_fw_is_work_channel(agx_fw_channel_t ch) {
    return ch == AGX_FW_CHAN_TA ||
           ch == AGX_FW_CHAN_3D ||
           ch == AGX_FW_CHAN_COMPUTE ||
           ch == AGX_FW_CHAN_BLIT;
}

static void agx_fw_update_concurrency_stats(agx_fw_queue_mgr_t *mgr) {
    uint32_t active_channels = 0u;
    for (uint32_t c = 0u; c < (uint32_t)AGX_FW_CHAN_COUNT; ++c) {
        if (c == (uint32_t)AGX_FW_CHAN_FWCTRL) {
            continue;
        }
        if (mgr->channels[c].active_inflight > 0u) {
            ++active_channels;
        }
    }
    if (active_channels > mgr->perf.max_concurrent_channels) {
        mgr->perf.max_concurrent_channels = active_channels;
    }
    if (active_channels >= 2u) {
        mgr->perf.overlapped_submissions++;
    }
}

static void agx_fw_init_tvb_pool(agx_tvb_pool_t *tvb,
                                 const agx_hw_profile_t *profile) {
    /* Scale initial TVB / Parameter Buffer budget to GPU core & cluster count */
    uint32_t base_blocks = 256u; /* 16 MiB baseline for 8-core G13G */
    if (profile->max_gpu_cores >= 32u) {
        base_blocks = 1024u; /* 64 MiB initial for M2 Max / M4 Max 38-40c */
    } else if (profile->max_gpu_cores >= 16u) {
        base_blocks = 512u;  /* 32 MiB initial for M2 Pro 19c */
    } else if (profile->max_gpu_cores >= 10u) {
        base_blocks = 320u;  /* 20 MiB initial for M2 / M4 10c */
    }

    tvb->block_size_bytes          = AGX_TVB_BLOCK_SIZE_BYTES;
    tvb->min_blocks                = base_blocks;
    tvb->allocated_blocks          = base_blocks;
    tvb->reserved_blocks           = 0u;
    tvb->max_blocks                = base_blocks * 8u;
    tvb->high_watermark_pct        = 75u;
    tvb->peak_blocks_used          = 0u;
    tvb->grow_events_handled       = 0ULL;
    tvb->proactive_grows           = 0ULL;
    tvb->partial_renders_avoided   = 0ULL;
    tvb->partial_renders_triggered = 0ULL;
}

static bool agx_fw_va_valid_for_profile(const agx_hw_profile_t *profile,
                                        uint64_t gpu_va,
                                        uint32_t bytes) {
    if (profile == NULL || gpu_va == 0ULL) {
        return false;
    }
    /* Allow RTKit firmware high-VA window (TTBR1) or user TTBR0 VA window */
    if (gpu_va >= profile->rtkit_private_vm_base) {
        uint64_t off = gpu_va - profile->rtkit_private_vm_base;
        if (off >= profile->rtkit_private_vm_size) {
            return false;
        }
        return (uint64_t)bytes <= (profile->rtkit_private_vm_size - off);
    }
    uint64_t va_limit = 1ULL << profile->uat_va_bits;
    if (gpu_va >= va_limit) {
        return false;
    }
    return (uint64_t)bytes <= (va_limit - gpu_va);
}

static bool agx_fw_ring_has_space(const agx_fw_channel_ring_t *ring) {
    if (ring == NULL || ring->capacity < 2u) {
        return false;
    }
    uint32_t next_wptr = (ring->cpu_wptr + 1u) % ring->capacity;
    return next_wptr != ring->gpu_done_ptr;
}

static bool agx_fw_done_ptr_reached(uint32_t observed,
                                    uint32_t expected,
                                    uint32_t wptr,
                                    uint32_t capacity) {
    if (capacity == 0u || observed >= capacity ||
        expected >= capacity || wptr >= capacity) {
        return false;
    }
    if (observed == expected) {
        return true;
    }
    /* Check if observed lies in cyclic interval [expected, wptr] */
    uint32_t dist_obs = (observed + capacity - expected) % capacity;
    uint32_t dist_end = (wptr + capacity - expected) % capacity;
    return dist_obs <= dist_end;
}

static uint64_t agx_fw_min_pending_fence(const agx_fw_queue_mgr_t *mgr) {
    uint64_t min_pending = UINT64_MAX;
    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_job_state_t st = mgr->inflight[i].state;
        if (st == AGX_JOB_SUBMITTED || st == AGX_JOB_HUNG) {
            if (mgr->inflight[i].wddm_monitored_fence < min_pending) {
                min_pending = mgr->inflight[i].wddm_monitored_fence;
            }
        }
    }
    return min_pending;
}

static uint64_t agx_fw_next_pending_above(const agx_fw_queue_mgr_t *mgr, uint64_t fence) {
    uint64_t next_p = UINT64_MAX;
    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_job_state_t st = mgr->inflight[i].state;
        if (st == AGX_JOB_SUBMITTED || st == AGX_JOB_HUNG) {
            uint64_t pf = mgr->inflight[i].wddm_monitored_fence;
            if (pf > fence && pf < next_p) {
                next_p = pf;
            }
        }
    }
    return next_p;
}

static void agx_fw_record_retired_fence(agx_fw_queue_mgr_t *mgr, uint64_t fence) {
    if (mgr == NULL || fence == 0ULL) {
        return;
    }
    /* Directly advance watermark if no older job is pending */
    const uint64_t min_pending = agx_fw_min_pending_fence(mgr);
    if (fence < min_pending) {
        if (fence > mgr->completed_wddm_fence) {
            mgr->completed_wddm_fence = fence;
        }
        return;
    }
    /* Coalesce OOO fences sharing the same pending-job interval (p_m, p_{m+1})
     * so retired_ooo[] can never overflow regardless of OOO burst length */
    const uint64_t ceil_p = agx_fw_next_pending_above(mgr, fence);
    for (uint32_t i = 0u; i < mgr->retired_ooo_count; ++i) {
        if (agx_fw_next_pending_above(mgr, mgr->retired_ooo[i]) == ceil_p) {
            if (fence > mgr->retired_ooo[i]) {
                mgr->retired_ooo[i] = fence;
            }
            return;
        }
    }
    if (mgr->retired_ooo_count < AGX_FW_MAX_INFLIGHT) {
        mgr->retired_ooo[mgr->retired_ooo_count++] = fence;
    }
}

static void agx_fw_advance_fence_watermark(agx_fw_queue_mgr_t *mgr) {
    if (mgr == NULL) {
        return;
    }
    const uint64_t min_pending = agx_fw_min_pending_fence(mgr);

    uint32_t write_idx = 0u;
    for (uint32_t i = 0u; i < mgr->retired_ooo_count; ++i) {
        uint64_t f = mgr->retired_ooo[i];
        if (f < min_pending) {
            if (f > mgr->completed_wddm_fence) {
                mgr->completed_wddm_fence = f;
            }
        } else {
            mgr->retired_ooo[write_idx++] = f;
        }
    }
    mgr->retired_ooo_count = write_idx;
}

/* ==========================================================================
 * Wire Encoders (G13 / G14 / G16X RunCommand & FWCtrl Messages)
 * ========================================================================== */

bool agx_fw_encode_run_msg(const agx_hw_profile_t *profile,
                           agx_fw_channel_t channel,
                           uint64_t queue_info_gpu_va,
                           uint32_t ring_wptr,
                           uint32_t event_slot,
                           bool new_queue,
                           uint64_t timestamp,
                           uint8_t out_msg[AGX_FW_RUN_MSG_SIZE]) {
    if (profile == NULL || out_msg == NULL || queue_info_gpu_va == 0ULL) {
        return false;
    }
    if (!agx_fw_is_work_channel(channel)) {
        return false;
    }
    if (event_slot >= 128u) {
        return false;
    }

    agx_fw_zero_mem(out_msg, AGX_FW_RUN_MSG_SIZE);

    /*
     * 48-byte (0x30) Apple AGX RunCommand work-queue descriptor:
     *  +0x00: msg_type / schema tag (low16 = pipe_type, high16 = fw_schema)
     *  +0x04: event_slot (0..127)
     *  +0x08: queue_info_gpu_va (64-bit)
     *  +0x10: ring_wptr (head / publish pointer)
     *  +0x14: flags (bit 0 = new_queue, bit 1 = multi_cluster, bit 2 = ascwrap_v6)
     *  +0x18: timestamp (64-bit monotonic)
     *  +0x20: chip_id (32-bit)
     *  +0x24: generation (32-bit)
     *  +0x28: reserved (8 bytes)
     */
    uint32_t header = ((uint32_t)channel & 0xFFFFu) |
                      (((uint32_t)profile->fw_schema & 0xFFFFu) << 16u);
    uint32_t flags = new_queue ? 1u : 0u;
    if (agx_hw_profile_has_cap(profile, AGX_CAP_MULTI_CLUSTER)) {
        flags |= (1u << 1u);
    }
    if (agx_hw_profile_has_cap(profile, AGX_CAP_ASCWRAP_V6)) {
        flags |= (1u << 2u);
    }

    agx_put_le32(out_msg + 0x00u, header);
    agx_put_le32(out_msg + 0x04u, event_slot);
    agx_put_le64(out_msg + 0x08u, queue_info_gpu_va);
    agx_put_le32(out_msg + 0x10u, ring_wptr);
    agx_put_le32(out_msg + 0x14u, flags);
    agx_put_le64(out_msg + 0x18u, timestamp);
    agx_put_le32(out_msg + 0x20u, profile->chip_id);
    agx_put_le32(out_msg + 0x24u, (uint32_t)profile->generation);
    return true;
}

bool agx_fw_encode_fwctrl_msg(agx_fwctrl_op_t op,
                              uint32_t context_id,
                              uint32_t arg0,
                              uint64_t arg1,
                              uint8_t out_msg[AGX_FW_CTRL_MSG_SIZE]) {
    if (out_msg == NULL || context_id >= AGX_UAT_MAX_CONTEXTS) {
        return false;
    }
    agx_fw_zero_mem(out_msg, AGX_FW_CTRL_MSG_SIZE);
    /*
     * 20-byte (0x14) Apple AGX FWCtrl channel message:
     *  +0x00: opcode (u32)
     *  +0x04: context_id (u32)
     *  +0x08: arg0 (u32)
     *  +0x0C: arg1 (u64)
     */
    agx_put_le32(out_msg + 0x00u, (uint32_t)op);
    agx_put_le32(out_msg + 0x04u, context_id);
    agx_put_le32(out_msg + 0x08u, arg0);
    agx_put_le64(out_msg + 0x0Cu, arg1);
    return true;
}

/* ==========================================================================
 * Lifecycle & Channel Binding
 * ========================================================================== */

agx_fw_status_t agx_fw_queue_mgr_init(agx_fw_queue_mgr_t *mgr,
                                      const agx_hw_profile_t *profile,
                                      const agx_asc_mmio_ops_t *mmio_ops) {
    if (mgr == NULL || profile == NULL || !agx_hw_profile_validate(profile)) {
        return AGX_FW_ERR_INVALID_ARG;
    }

    agx_fw_zero_mem(mgr, sizeof(*mgr));
    mgr->profile = profile;
    if (mmio_ops != NULL) {
        mgr->mmio = *mmio_ops;
    }
    mgr->default_timeout_ms = AGX_FW_DEFAULT_TDR_TIMEOUT_MS;
    mgr->max_consecutive_tdr = AGX_FW_MAX_CONSECUTIVE_TDR;
    mgr->tdr.state = AGX_TDR_HEALTHY;
    agx_fw_init_tvb_pool(&mgr->tvb, profile);

    for (uint32_t c = 0u; c < (uint32_t)AGX_FW_CHAN_COUNT; ++c) {
        mgr->channels[c].channel = (agx_fw_channel_t)c;
        mgr->channels[c].capacity = (c == (uint32_t)AGX_FW_CHAN_FWCTRL)
                                        ? AGX_FW_CTRL_RING_DEFAULT_CAP
                                        : AGX_FW_WORK_RING_DEFAULT_CAP;
        mgr->channels[c].entry_size_bytes = (c == (uint32_t)AGX_FW_CHAN_FWCTRL)
                                                ? AGX_FW_CTRL_MSG_SIZE
                                                : 8u;
        mgr->channels[c].first_run_pending = true;
    }

    mgr->initialized = true;
    return AGX_FW_OK;
}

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
                                    volatile uint32_t *hw_stamp_ptr) {
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if ((uint32_t)channel >= (uint32_t)AGX_FW_CHAN_COUNT) {
        return AGX_FW_ERR_INVALID_CHANNEL;
    }
    if (capacity < 2u || event_slot >= 128u) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if (!agx_fw_va_valid_for_profile(mgr->profile, queue_info_gpu_va, 64u) ||
        !agx_fw_va_valid_for_profile(mgr->profile, ring_gpu_va, 64u)) {
        return AGX_FW_ERR_VA_OUT_OF_RANGE;
    }

    agx_fw_channel_ring_t *ch = &mgr->channels[(uint32_t)channel];
    ch->channel = channel;
    ch->capacity = capacity;
    ch->entry_size_bytes = (channel == AGX_FW_CHAN_FWCTRL)
                               ? AGX_FW_CTRL_MSG_SIZE
                               : 8u;
    ch->queue_info_gpu_va = queue_info_gpu_va;
    ch->ring_gpu_va = ring_gpu_va;
    ch->ring_cpu = ring_cpu;
    ch->ctrl_ring_cpu = ctrl_ring_cpu;
    ch->hw_cpu_wptr = hw_cpu_wptr;
    ch->hw_gpu_done = hw_gpu_done;
    ch->hw_stamp_ptr = hw_stamp_ptr;
    ch->cpu_wptr = 0u;
    ch->gpu_done_ptr = 0u;
    ch->last_allocated_stamp = 0u;
    ch->observed_stamp = 0u;
    ch->event_slot = event_slot;
    ch->first_run_pending = true;
    ch->doorbell_pending = false;
    ch->pending_doorbell_count = 0u;
    ch->active_inflight = 0u;
    ch->initialized = true;

    if (hw_cpu_wptr != NULL) {
        *hw_cpu_wptr = 0u;
    }
    if (hw_gpu_done != NULL) {
        *hw_gpu_done = 0u;
    }
    if (hw_stamp_ptr != NULL) {
        *hw_stamp_ptr = 0u;
    }
    return AGX_FW_OK;
}

/* ==========================================================================
 * gfx-asc Doorbell Transport
 * ========================================================================== */

agx_fw_status_t agx_fw_ring_doorbell(agx_fw_queue_mgr_t *mgr,
                                     agx_fw_channel_t channel,
                                     uint32_t endpoint,
                                     uint64_t payload,
                                     uint64_t *out_mmio_addr) {
    if (mgr == NULL || !mgr->initialized || mgr->profile == NULL) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if ((uint32_t)channel >= (uint32_t)AGX_FW_CHAN_COUNT) {
        return AGX_FW_ERR_INVALID_CHANNEL;
    }

    const bool is_v6 = agx_hw_profile_has_cap(mgr->profile, AGX_CAP_ASCWRAP_V6);
    const uint64_t asc_base = mgr->profile->gfx_asc.base;
    const uint64_t inbox_ctrl = asc_base + AGX_ASC_INBOX_CTRL_OFF;
    const uint64_t inbox0 = asc_base + AGX_ASC_INBOX0_OFF;
    const uint64_t inbox1 = asc_base + AGX_ASC_INBOX1_OFF;
    const uint64_t doorbell_reg = is_v6
                                      ? (asc_base + AGX_ASC_V6_DOORBELL_OFF)
                                      : inbox0;

    if (!agx_hw_profile_mmio_contains(mgr->profile, inbox_ctrl, 4u) ||
        !agx_hw_profile_mmio_contains(mgr->profile, inbox0, 16u) ||
        !agx_hw_profile_mmio_contains(mgr->profile, doorbell_reg, 8u)) {
        return AGX_FW_ERR_MMIO_OUT_OF_BOUNDS;
    }

    if (mgr->mmio.memory_barrier != NULL) {
        mgr->mmio.memory_barrier(mgr->mmio.ctx);
    }

    /* Check mailbox full bit if MMIO read32 callback is installed */
    if (mgr->mmio.read32 != NULL) {
        uint32_t ctrl = 0u;
        if (!mgr->mmio.read32(mgr->mmio.ctx, inbox_ctrl, &ctrl)) {
            return AGX_FW_ERR_DOORBELL_FAILED;
        }
        if ((ctrl & AGX_ASC_MAILBOX_FULL_BIT) != 0u) {
            return AGX_FW_ERR_DOORBELL_FAILED;
        }
    }

    /* Write RTKit inbox message: payload to INBOX0, endpoint to INBOX1 (or v6 doorbell) */
    if (mgr->mmio.write64 != NULL) {
        if (!mgr->mmio.write64(mgr->mmio.ctx, inbox0, payload)) {
            return AGX_FW_ERR_DOORBELL_FAILED;
        }
        if (is_v6) {
            /* ascwrap-v6 commits doorbell via dedicated doorbell register + endpoint */
            uint64_t v6_word = ((uint64_t)(endpoint & 0xFFu)) |
                               (((uint64_t)channel & 0xFFu) << 8u) |
                               ((payload & 0xFFFFFFFFULL) << 16u);
            if (!mgr->mmio.write64(mgr->mmio.ctx, doorbell_reg, v6_word)) {
                return AGX_FW_ERR_DOORBELL_FAILED;
            }
        } else {
            if (!mgr->mmio.write64(mgr->mmio.ctx, inbox1, (uint64_t)(endpoint & 0xFFu))) {
                return AGX_FW_ERR_DOORBELL_FAILED;
            }
        }
    } else if (mgr->mmio.write32 != NULL) {
        if (!mgr->mmio.write32(mgr->mmio.ctx, inbox0,
                               (uint32_t)(payload & 0xFFFFFFFFULL)) ||
            !mgr->mmio.write32(mgr->mmio.ctx, inbox0 + 4u,
                               (uint32_t)(payload >> 32u)) ||
            !mgr->mmio.write32(mgr->mmio.ctx, inbox1, endpoint & 0xFFu)) {
            return AGX_FW_ERR_DOORBELL_FAILED;
        }
    }

    mgr->channels[(uint32_t)channel].doorbell_count++;
    if (out_mmio_addr != NULL) {
        *out_mmio_addr = doorbell_reg;
    }
    return AGX_FW_OK;
}

/* ==========================================================================
 * Work Submission & Monotone Stamp / Fence Allocation
 * ========================================================================== */

agx_fw_status_t agx_fw_submit_work(agx_fw_queue_mgr_t *mgr,
                                   const agx_fw_work_desc_t *desc,
                                   agx_fw_submit_receipt_t *receipt) {
    if (mgr == NULL || !mgr->initialized || desc == NULL) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if (mgr->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return AGX_FW_ERR_ADAPTER_REMOVED;
    }
    if (mgr->tdr.state != AGX_TDR_HEALTHY) {
        return AGX_FW_ERR_HUNG_OR_RESETTING;
    }
    if (!agx_fw_is_work_channel(desc->channel)) {
        return AGX_FW_ERR_INVALID_CHANNEL;
    }
    if ((desc->flags & AGX_FW_WORK_FLAG_HAS_BARRIER) != 0u &&
        !agx_fw_is_work_channel(desc->wait_channel)) {
        return AGX_FW_ERR_INVALID_CHANNEL;
    }
    if (desc->context_id < AGX_UAT_USER_CONTEXT_MIN ||
        desc->context_id > AGX_UAT_QUAL_CONTEXT) {
        return AGX_FW_ERR_INVALID_CONTEXT;
    }
    if (agx_fw_context_is_banned(mgr, desc->context_id)) {
        return AGX_FW_ERR_CONTEXT_BANNED;
    }
    if (desc->work_cmd_bytes == 0u ||
        (desc->work_cmd_gpu_va & 0x3FULL) != 0ULL ||
        !agx_fw_va_valid_for_profile(mgr->profile, desc->work_cmd_gpu_va,
                                     desc->work_cmd_bytes)) {
        return AGX_FW_ERR_VA_OUT_OF_RANGE;
    }
    if (desc->wddm_monitored_fence == 0ULL ||
        desc->wddm_monitored_fence <= mgr->last_submitted_wddm_fence) {
        return AGX_FW_ERR_NON_MONOTONE_FENCE;
    }

    agx_fw_channel_ring_t *ch = &mgr->channels[(uint32_t)desc->channel];
    if (!ch->initialized) {
        return AGX_FW_ERR_INVALID_STATE;
    }
    if (!agx_fw_ring_has_space(ch)) {
        return AGX_FW_ERR_RING_FULL;
    }
    if (mgr->inflight_count >= AGX_FW_MAX_INFLIGHT) {
        return AGX_FW_ERR_INFLIGHT_FULL;
    }

    /* Find free inflight slot */
    uint32_t slot_idx = AGX_FW_MAX_INFLIGHT;
    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        if (mgr->inflight[i].state == AGX_JOB_EMPTY) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == AGX_FW_MAX_INFLIGHT) {
        return AGX_FW_ERR_INFLIGHT_FULL;
    }

    /* Allocate monotone 32-bit hardware stamp (wrapping safely by +0x100) */
    uint32_t next_stamp = ch->last_allocated_stamp + AGX_FW_STAMP_STRIDE;
    if (next_stamp == 0u) {
        next_stamp = AGX_FW_STAMP_STRIDE;
    }

    uint32_t ring_idx = ch->cpu_wptr;
    uint32_t next_wptr = (ring_idx + 1u) % ch->capacity;
    bool is_new_queue = ch->first_run_pending ||
                        ((desc->flags & AGX_FW_WORK_FLAG_NEW_QUEUE) != 0u);

    uint8_t run_msg[AGX_FW_RUN_MSG_SIZE];
    if (!agx_fw_encode_run_msg(mgr->profile, desc->channel,
                               ch->queue_info_gpu_va, next_wptr,
                               ch->event_slot, is_new_queue,
                               desc->submit_tick_ms, run_msg)) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    /* Encode GPU-side cross-channel barrier dependency in run_msg[+0x28..+0x2F] */
    if ((desc->flags & AGX_FW_WORK_FLAG_HAS_BARRIER) != 0u) {
        agx_put_le32(run_msg + 0x28u, ((uint32_t)desc->wait_channel & 0xFFu) | (1u << 31u));
        agx_put_le32(run_msg + 0x2Cu, desc->wait_stamp);
        mgr->perf.barrier_submissions++;
    }

    /* Publish command pointer into the work queue ring */
    if (ch->ring_cpu != NULL) {
        ch->ring_cpu[ring_idx] = desc->work_cmd_gpu_va;
    }

    const bool defer_db = (desc->flags & AGX_FW_WORK_FLAG_DEFER_DOORBELL) != 0u;
    uint64_t db_payload = ((uint64_t)desc->channel) |
                          (((uint64_t)ch->event_slot & 0xFFULL) << 8u) |
                          (((uint64_t)next_wptr & 0xFFFFULL) << 16u) |
                          (((uint64_t)next_stamp) << 32u);
    uint64_t db_mmio = 0ULL;

    if (!defer_db) {
        /* agx_fw_ring_doorbell issues the single required memory barrier before MMIO */
        agx_fw_status_t db_st = agx_fw_ring_doorbell(mgr, desc->channel,
                                                     AGX_ASC_EP_DOORBELL,
                                                     db_payload, &db_mmio);
        if (db_st != AGX_FW_OK) {
            return db_st;
        }
        ch->doorbell_pending = false;
        ch->pending_doorbell_count = 0u;
    } else {
        ch->doorbell_pending = true;
        ch->pending_doorbell_count++;
    }

    /* Commit ring pointers & hardware stamp */
    ch->cpu_wptr = next_wptr;
    if (ch->hw_cpu_wptr != NULL) {
        *ch->hw_cpu_wptr = next_wptr;
    }
    ch->last_allocated_stamp = next_stamp;
    ch->first_run_pending = false;
    ch->total_submitted++;
    ch->active_inflight++;

    agx_fw_inflight_job_t *job = &mgr->inflight[slot_idx];
    job->state = AGX_JOB_SUBMITTED;
    job->channel = desc->channel;
    job->context_id = desc->context_id;
    job->expected_done_ptr = next_wptr;
    job->hw_stamp = next_stamp;
    job->wddm_monitored_fence = desc->wddm_monitored_fence;
    job->work_cmd_gpu_va = desc->work_cmd_gpu_va;
    job->submit_tick_ms = desc->submit_tick_ms;
    job->timeout_ms = (desc->timeout_ms != 0ULL) ? desc->timeout_ms
                                                 : mgr->default_timeout_ms;
    job->wait_channel = desc->wait_channel;
    job->wait_stamp = desc->wait_stamp;
    job->flags = desc->flags;

    mgr->inflight_count++;
    mgr->last_submitted_wddm_fence = desc->wddm_monitored_fence;
    agx_fw_update_concurrency_stats(mgr);

    if (receipt != NULL) {
        receipt->channel = desc->channel;
        receipt->ring_slot_index = ring_idx;
        receipt->new_cpu_wptr = next_wptr;
        receipt->hw_stamp = next_stamp;
        receipt->wddm_monitored_fence = desc->wddm_monitored_fence;
        receipt->doorbell_mmio_addr = db_mmio;
        receipt->doorbell_payload = db_payload;
        agx_fw_copy_mem(receipt->run_msg, run_msg, AGX_FW_RUN_MSG_SIZE);
    }

    return AGX_FW_OK;
}

agx_fw_status_t agx_fw_flush_doorbells(agx_fw_queue_mgr_t *mgr,
                                       uint32_t *out_doorbells_rung) {
    if (out_doorbells_rung != NULL) {
        *out_doorbells_rung = 0u;
    }
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }

    uint32_t rung = 0u;
    for (uint32_t c = 0u; c < (uint32_t)AGX_FW_CHAN_COUNT; ++c) {
        if (c == (uint32_t)AGX_FW_CHAN_FWCTRL) {
            continue;
        }
        agx_fw_channel_ring_t *ch = &mgr->channels[c];
        if (!ch->initialized || !ch->doorbell_pending) {
            continue;
        }
        uint64_t db_payload = ((uint64_t)c) |
                              (((uint64_t)ch->event_slot & 0xFFULL) << 8u) |
                              (((uint64_t)ch->cpu_wptr & 0xFFFFULL) << 16u) |
                              (((uint64_t)ch->last_allocated_stamp) << 32u);
        agx_fw_status_t st = agx_fw_ring_doorbell(mgr, (agx_fw_channel_t)c,
                                                  AGX_ASC_EP_DOORBELL,
                                                  db_payload, NULL);
        if (st != AGX_FW_OK) {
            return st;
        }
        if (ch->pending_doorbell_count > 1u) {
            mgr->perf.coalesced_doorbells_saved += (uint64_t)(ch->pending_doorbell_count - 1u);
        }
        ch->doorbell_pending = false;
        ch->pending_doorbell_count = 0u;
        ++rung;
    }

    if (out_doorbells_rung != NULL) {
        *out_doorbells_rung = rung;
    }
    return AGX_FW_OK;
}

agx_fw_status_t agx_fw_submit_batch(agx_fw_queue_mgr_t *mgr,
                                    const agx_fw_work_desc_t *descs,
                                    uint32_t count,
                                    agx_fw_submit_receipt_t *out_receipts,
                                    uint32_t *out_doorbells_rung) {
    if (out_doorbells_rung != NULL) {
        *out_doorbells_rung = 0u;
    }
    if (mgr == NULL || !mgr->initialized || descs == NULL || count == 0u) {
        return AGX_FW_ERR_INVALID_ARG;
    }

    for (uint32_t i = 0u; i < count; ++i) {
        agx_fw_work_desc_t d = descs[i];
        d.flags |= AGX_FW_WORK_FLAG_DEFER_DOORBELL;
        agx_fw_submit_receipt_t *rec = (out_receipts != NULL) ? &out_receipts[i] : NULL;
        agx_fw_status_t st = agx_fw_submit_work(mgr, &d, rec);
        if (st != AGX_FW_OK) {
            (void)agx_fw_flush_doorbells(mgr, out_doorbells_rung);
            return st;
        }
    }

    mgr->perf.batch_submissions++;
    return agx_fw_flush_doorbells(mgr, out_doorbells_rung);
}

/* ==========================================================================
 * TVB (Tiled Vertex Buffer) Auto-Scaling & Power State Control
 * ========================================================================== */

agx_fw_status_t agx_fw_tvb_reserve_for_scene(agx_fw_queue_mgr_t *mgr,
                                             uint32_t width_px,
                                             uint32_t height_px,
                                             uint32_t estimated_primitives,
                                             uint32_t *out_blocks_allocated) {
    if (mgr == NULL || !mgr->initialized || width_px == 0u || height_px == 0u) {
        return AGX_FW_ERR_INVALID_ARG;
    }

    /* Compute 32x32 Apple TBDR tile grid & parameter buffer block demand (64-bit overflow-safe) */
    const uint64_t tiles_x = ((uint64_t)width_px + AGX_TBDR_TILE_DIM_PX - 1ULL) / AGX_TBDR_TILE_DIM_PX;
    const uint64_t tiles_y = ((uint64_t)height_px + AGX_TBDR_TILE_DIM_PX - 1ULL) / AGX_TBDR_TILE_DIM_PX;
    const uint64_t total_tiles = tiles_x * tiles_y;
    /* ~128B per tile list header + ~48B binned vertex/index record per primitive */
    const uint64_t tile_bytes = (total_tiles > (UINT64_MAX / 128ULL))
                                    ? UINT64_MAX
                                    : (total_tiles * 128ULL);
    const uint64_t prim_bytes = (uint64_t)estimated_primitives * 48ULL;
    const uint64_t est_bytes  = (tile_bytes > UINT64_MAX - prim_bytes)
                                    ? UINT64_MAX
                                    : (tile_bytes + prim_bytes);
    uint64_t needed_u64 = (est_bytes > UINT64_MAX - (AGX_TVB_BLOCK_SIZE_BYTES - 1ULL))
                              ? (UINT64_MAX / AGX_TVB_BLOCK_SIZE_BYTES)
                              : ((est_bytes + AGX_TVB_BLOCK_SIZE_BYTES - 1ULL) /
                                 AGX_TVB_BLOCK_SIZE_BYTES);
    if (needed_u64 < 16ULL) {
        needed_u64 = 16ULL;
    }

    agx_tvb_pool_t *tvb = &mgr->tvb;
    if (needed_u64 > (uint64_t)tvb->max_blocks) {
        needed_u64 = (uint64_t)tvb->max_blocks;
    }
    const uint32_t needed_blocks = (uint32_t)needed_u64;
    const uint64_t projected_u64 = (uint64_t)tvb->reserved_blocks + (uint64_t)needed_blocks;
    const uint64_t watermark_u64 = ((uint64_t)tvb->allocated_blocks *
                                    (uint64_t)tvb->high_watermark_pct) / 100ULL;

    if (projected_u64 >= watermark_u64 && tvb->allocated_blocks < tvb->max_blocks) {
        uint64_t target_u64 = projected_u64 + (projected_u64 / 4ULL);
        uint64_t new_alloc_u64 = (uint64_t)tvb->allocated_blocks * 2ULL;
        while (new_alloc_u64 < target_u64 && new_alloc_u64 < (uint64_t)tvb->max_blocks) {
            new_alloc_u64 *= 2ULL;
        }
        if (new_alloc_u64 > (uint64_t)tvb->max_blocks) {
            new_alloc_u64 = (uint64_t)tvb->max_blocks;
        }
        const uint32_t new_alloc = (uint32_t)new_alloc_u64;
        tvb->allocated_blocks = new_alloc;
        tvb->proactive_grows++;
        tvb->partial_renders_avoided++;

        if (mgr->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
            (void)agx_fw_submit_fwctrl(mgr, AGX_FWCTRL_OP_GROW_TVB, 0u,
                                       new_alloc,
                                       (uint64_t)new_alloc * (uint64_t)tvb->block_size_bytes,
                                       NULL);
        }
    }

    if (projected_u64 > (uint64_t)tvb->allocated_blocks) {
        /* Saturated max_blocks: fallback partial render unavoidable */
        tvb->partial_renders_triggered++;
        tvb->reserved_blocks = tvb->allocated_blocks;
    } else {
        tvb->reserved_blocks = (uint32_t)projected_u64;
    }

    if (tvb->reserved_blocks > tvb->peak_blocks_used) {
        tvb->peak_blocks_used = tvb->reserved_blocks;
    }
    if (out_blocks_allocated != NULL) {
        *out_blocks_allocated = needed_blocks;
    }
    return AGX_FW_OK;
}

void agx_fw_tvb_release_scene(agx_fw_queue_mgr_t *mgr, uint32_t blocks_used) {
    if (mgr == NULL || !mgr->initialized) {
        return;
    }
    if (blocks_used >= mgr->tvb.reserved_blocks) {
        mgr->tvb.reserved_blocks = 0u;
    } else {
        mgr->tvb.reserved_blocks -= blocks_used;
    }
}

agx_fw_status_t agx_fw_apply_perf_state(agx_fw_queue_mgr_t *mgr,
                                        uint32_t pstate,
                                        uint32_t target_freq_mhz) {
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if (!mgr->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
        return AGX_FW_ERR_INVALID_STATE;
    }
    return agx_fw_submit_fwctrl(mgr, AGX_FWCTRL_OP_SET_PERF_STATE, 0u,
                                pstate, (uint64_t)target_freq_mhz, NULL);
}

agx_fw_status_t agx_fw_submit_fwctrl(agx_fw_queue_mgr_t *mgr,
                                     agx_fwctrl_op_t op,
                                     uint32_t context_id,
                                     uint32_t arg0,
                                     uint64_t arg1,
                                     uint64_t *out_doorbell_addr) {
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if (mgr->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return AGX_FW_ERR_ADAPTER_REMOVED;
    }

    agx_fw_channel_ring_t *ch = &mgr->channels[(uint32_t)AGX_FW_CHAN_FWCTRL];
    if (!ch->initialized) {
        return AGX_FW_ERR_INVALID_STATE;
    }
    if (!agx_fw_ring_has_space(ch)) {
        return AGX_FW_ERR_RING_FULL;
    }

    uint8_t msg[AGX_FW_CTRL_MSG_SIZE];
    if (!agx_fw_encode_fwctrl_msg(op, context_id, arg0, arg1, msg)) {
        return AGX_FW_ERR_INVALID_CONTEXT;
    }

    uint32_t slot = ch->cpu_wptr;
    if (ch->ctrl_ring_cpu != NULL) {
        agx_fw_copy_mem(ch->ctrl_ring_cpu + (size_t)slot * AGX_FW_CTRL_MSG_SIZE,
                        msg, AGX_FW_CTRL_MSG_SIZE);
    }
    uint32_t next_wptr = (slot + 1u) % ch->capacity;

    uint64_t db_payload = ((uint64_t)op) |
                          (((uint64_t)context_id & 0xFFULL) << 8u) |
                          (((uint64_t)next_wptr & 0xFFFFULL) << 16u);
    agx_fw_status_t st = agx_fw_ring_doorbell(mgr, AGX_FW_CHAN_FWCTRL,
                                              AGX_ASC_EP_FIRMWARE,
                                              db_payload, out_doorbell_addr);
    if (st != AGX_FW_OK) {
        return st;
    }

    ch->cpu_wptr = next_wptr;
    if (ch->hw_cpu_wptr != NULL) {
        *ch->hw_cpu_wptr = next_wptr;
    }
    ch->total_submitted++;
    return AGX_FW_OK;
}

/* ==========================================================================
 * Hardware Progress & Completion Polling
 * ========================================================================== */

agx_fw_status_t agx_fw_notify_hw_progress(agx_fw_queue_mgr_t *mgr,
                                          agx_fw_channel_t channel,
                                          uint32_t observed_stamp,
                                          uint32_t observed_done_ptr) {
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if ((uint32_t)channel >= (uint32_t)AGX_FW_CHAN_COUNT) {
        return AGX_FW_ERR_INVALID_CHANNEL;
    }
    agx_fw_channel_ring_t *ch = &mgr->channels[(uint32_t)channel];
    if (!ch->initialized || observed_done_ptr >= ch->capacity) {
        return AGX_FW_ERR_INVALID_ARG;
    }

    ch->observed_stamp = observed_stamp;
    ch->gpu_done_ptr = observed_done_ptr;
    if (ch->hw_stamp_ptr != NULL) {
        *ch->hw_stamp_ptr = observed_stamp;
    }
    if (ch->hw_gpu_done != NULL) {
        *ch->hw_gpu_done = observed_done_ptr;
    }
    return AGX_FW_OK;
}

uint32_t agx_fw_poll_completions(agx_fw_queue_mgr_t *mgr,
                                 agx_fw_completion_record_t *out_records,
                                 uint32_t max_records) {
    if (mgr == NULL || !mgr->initialized) {
        return 0u;
    }

    /* Pull latest mapped hardware registers if present */
    for (uint32_t c = 0u; c < (uint32_t)AGX_FW_CHAN_COUNT; ++c) {
        agx_fw_channel_ring_t *ch = &mgr->channels[c];
        if (!ch->initialized) {
            continue;
        }
        if (ch->hw_stamp_ptr != NULL) {
            ch->observed_stamp = *ch->hw_stamp_ptr;
        }
        if (ch->hw_gpu_done != NULL) {
            uint32_t d = *ch->hw_gpu_done;
            if (d < ch->capacity) {
                ch->gpu_done_ptr = d;
            }
        }
    }

    uint32_t completed_now = 0u;
    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_fw_inflight_job_t *job = &mgr->inflight[i];
        if (job->state != AGX_JOB_SUBMITTED) {
            continue;
        }
        agx_fw_channel_ring_t *ch = &mgr->channels[(uint32_t)job->channel];
        bool stamp_ok = agx_fw_stamp_reached(ch->observed_stamp, job->hw_stamp);
        bool ptr_ok = agx_fw_done_ptr_reached(ch->gpu_done_ptr,
                                              job->expected_done_ptr,
                                              ch->cpu_wptr,
                                              ch->capacity);
        if (stamp_ok && ptr_ok) {
            if (out_records != NULL && completed_now < max_records) {
                out_records[completed_now].channel = job->channel;
                out_records[completed_now].context_id = job->context_id;
                out_records[completed_now].hw_stamp = job->hw_stamp;
                out_records[completed_now].wddm_monitored_fence = job->wddm_monitored_fence;
                out_records[completed_now].final_state = AGX_JOB_COMPLETED;
                out_records[completed_now].faulted = false;
            }
            ++completed_now;
            ch->total_completed++;
            if (ch->active_inflight > 0u) {
                ch->active_inflight--;
            }
            const uint64_t retired_fence = job->wddm_monitored_fence;
            agx_fw_zero_mem(job, sizeof(*job));
            if (mgr->inflight_count > 0u) {
                mgr->inflight_count--;
            }
            agx_fw_record_retired_fence(mgr, retired_fence);
        }
    }

    if (completed_now > 0u) {
        agx_fw_advance_fence_watermark(mgr);
        /* Successful forward progress resets consecutive TDR counter */
        if (mgr->tdr.state == AGX_TDR_HEALTHY) {
            mgr->tdr.consecutive_tdr_count = 0u;
        }
    }

    return completed_now;
}

/* ==========================================================================
 * Hang Detection & TDR (Timeout Detection and Recovery) State Machine
 * ========================================================================== */

bool agx_fw_check_hang(agx_fw_queue_mgr_t *mgr,
                       uint64_t now_ms,
                       uint32_t *out_hung_context_id,
                       agx_fw_channel_t *out_hung_channel,
                       uint64_t *out_hung_fence) {
    if (mgr == NULL || !mgr->initialized) {
        return false;
    }
    if (mgr->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return false;
    }

    /* Pick the oldest (lowest WDDM fence) timed-out job */
    int32_t oldest_idx = -1;
    uint64_t oldest_fence = UINT64_MAX;

    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_fw_inflight_job_t *job = &mgr->inflight[i];
        if (job->state != AGX_JOB_SUBMITTED && job->state != AGX_JOB_HUNG) {
            continue;
        }
        /* Guard against clock regression */
        if (now_ms < job->submit_tick_ms) {
            continue;
        }
        uint64_t elapsed = now_ms - job->submit_tick_ms;
        if (elapsed >= job->timeout_ms) {
            job->state = AGX_JOB_HUNG;
            if (job->wddm_monitored_fence < oldest_fence) {
                oldest_fence = job->wddm_monitored_fence;
                oldest_idx = (int32_t)i;
            }
        }
    }

    if (oldest_idx < 0) {
        return false;
    }

    agx_fw_inflight_job_t *hung = &mgr->inflight[oldest_idx];
    if (mgr->tdr.state == AGX_TDR_HEALTHY) {
        mgr->tdr.state = AGX_TDR_HANG_DETECTED;
    }
    mgr->tdr.last_hung_context_id = hung->context_id;
    mgr->tdr.last_hung_channel = hung->channel;
    mgr->tdr.last_hung_fence = hung->wddm_monitored_fence;
    mgr->tdr.last_fault_event = AGX_FW_EVENT_TIMEOUT;
    mgr->tdr.last_hang_tick_ms = now_ms;

    if (out_hung_context_id != NULL) {
        *out_hung_context_id = hung->context_id;
    }
    if (out_hung_channel != NULL) {
        *out_hung_channel = hung->channel;
    }
    if (out_hung_fence != NULL) {
        *out_hung_fence = hung->wddm_monitored_fence;
    }
    return true;
}

agx_fw_status_t agx_fw_report_fw_event(agx_fw_queue_mgr_t *mgr,
                                       agx_fw_event_kind_t event_kind,
                                       agx_fw_channel_t channel,
                                       uint32_t context_id,
                                       uint64_t now_ms) {
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if ((uint32_t)channel >= (uint32_t)AGX_FW_CHAN_COUNT) {
        return AGX_FW_ERR_INVALID_CHANNEL;
    }
    if (mgr->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return AGX_FW_ERR_ADAPTER_REMOVED;
    }

    if (event_kind == AGX_FW_EVENT_NONE ||
        event_kind == AGX_FW_EVENT_FLAG) {
        return AGX_FW_OK;
    }
    if (event_kind == AGX_FW_EVENT_GROW_TVB) {
        agx_tvb_pool_t *tvb = &mgr->tvb;
        tvb->grow_events_handled++;
        if (tvb->allocated_blocks < tvb->max_blocks) {
            uint32_t next_blocks = tvb->allocated_blocks * 2u;
            if (next_blocks > tvb->max_blocks) {
                next_blocks = tvb->max_blocks;
            }
            tvb->allocated_blocks = next_blocks;
            tvb->partial_renders_avoided++;
            if (mgr->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
                (void)agx_fw_submit_fwctrl(
                    mgr, AGX_FWCTRL_OP_GROW_TVB, context_id,
                    next_blocks,
                    (uint64_t)next_blocks * (uint64_t)tvb->block_size_bytes,
                    NULL);
            }
        }
        return AGX_FW_OK;
    }

    /* Fault / Timeout / ChannelError transitions directly into HANG_DETECTED */
    mgr->tdr.state = AGX_TDR_HANG_DETECTED;
    mgr->tdr.last_fault_event = event_kind;
    mgr->tdr.last_hung_channel = channel;
    mgr->tdr.last_hung_context_id = context_id;
    mgr->tdr.last_hang_tick_ms = now_ms;

    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_fw_inflight_job_t *job = &mgr->inflight[i];
        if (job->state == AGX_JOB_SUBMITTED &&
            (job->context_id == context_id || context_id == 0u) &&
            job->channel == channel) {
            job->state = AGX_JOB_HUNG;
            if (mgr->tdr.last_hung_fence == 0ULL ||
                job->wddm_monitored_fence < mgr->tdr.last_hung_fence) {
                mgr->tdr.last_hung_fence = job->wddm_monitored_fence;
            }
        }
    }
    return AGX_FW_OK;
}

agx_fw_status_t agx_fw_tdr_recover(agx_fw_queue_mgr_t *mgr,
                                   uint64_t now_ms,
                                   bool reset_all_contexts,
                                   agx_fw_completion_record_t *out_aborted,
                                   uint32_t max_aborted,
                                   uint32_t *out_aborted_count) {
    if (out_aborted_count != NULL) {
        *out_aborted_count = 0u;
    }
    if (mgr == NULL || !mgr->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }
    if (mgr->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return AGX_FW_ERR_ADAPTER_REMOVED;
    }
    if (mgr->tdr.state != AGX_TDR_HANG_DETECTED) {
        return AGX_FW_ERR_INVALID_STATE;
    }

    const uint32_t hung_ctx = mgr->tdr.last_hung_context_id;
    uint32_t affected_channel_mask = 0u;
    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_fw_inflight_job_t *job = &mgr->inflight[i];
        if (job->state == AGX_JOB_SUBMITTED || job->state == AGX_JOB_HUNG) {
            if (reset_all_contexts || job->context_id == hung_ctx) {
                affected_channel_mask |= (1u << (uint32_t)job->channel);
            }
        }
    }
    if (affected_channel_mask == 0u) {
        affected_channel_mask = (1u << (uint32_t)mgr->tdr.last_hung_channel);
    }

    /* Phase 1: QUIESCING (halt affected hardware pipes cleanly) */
    mgr->tdr.state = AGX_TDR_QUIESCING;
    if (mgr->mmio.quiesce_pipes != NULL) {
        if (!mgr->mmio.quiesce_pipes(mgr->mmio.ctx,
                                     reset_all_contexts ? 0u : hung_ctx,
                                     affected_channel_mask)) {
            mgr->tdr.state = AGX_TDR_FATAL_ADAPTER_REMOVED;
            return AGX_FW_ERR_ADAPTER_REMOVED;
        }
    }

    /* Issue CANCEL_CONTEXT over FWCtrl if channel is bound */
    if (mgr->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
        (void)agx_fw_submit_fwctrl(mgr, AGX_FWCTRL_OP_CANCEL_CONTEXT,
                                   reset_all_contexts ? 0u : hung_ctx,
                                   affected_channel_mask,
                                   mgr->tdr.last_hung_fence,
                                   NULL);
    }

    /* Phase 2: DRAINING (abort target jobs & signal WDDM MonitoredFences) */
    mgr->tdr.state = AGX_TDR_DRAINING;
    uint32_t aborted = 0u;
    for (uint32_t i = 0u; i < AGX_FW_MAX_INFLIGHT; ++i) {
        agx_fw_inflight_job_t *job = &mgr->inflight[i];
        if (job->state != AGX_JOB_SUBMITTED && job->state != AGX_JOB_HUNG) {
            continue;
        }
        bool match = reset_all_contexts ||
                     (job->context_id == hung_ctx) ||
                     (job->state == AGX_JOB_HUNG);
        if (!match) {
            continue;
        }

        if (out_aborted != NULL && aborted < max_aborted) {
            out_aborted[aborted].channel = job->channel;
            out_aborted[aborted].context_id = job->context_id;
            out_aborted[aborted].hw_stamp = job->hw_stamp;
            out_aborted[aborted].wddm_monitored_fence = job->wddm_monitored_fence;
            out_aborted[aborted].final_state = (job->state == AGX_JOB_HUNG)
                                                   ? AGX_JOB_RECOVERED
                                                   : AGX_JOB_ABORTED;
            out_aborted[aborted].faulted = true;
        }
        ++aborted;
        mgr->tdr.total_jobs_aborted++;

        const uint64_t aborted_fence = job->wddm_monitored_fence;
        if (mgr->channels[(uint32_t)job->channel].active_inflight > 0u) {
            mgr->channels[(uint32_t)job->channel].active_inflight--;
        }
        agx_fw_zero_mem(job, sizeof(*job));
        if (mgr->inflight_count > 0u) {
            mgr->inflight_count--;
        }
        agx_fw_record_retired_fence(mgr, aborted_fence);
    }

    /* Release stuck TVB parameter buffer reservations once all in-flight work is drained */
    if (mgr->inflight_count == 0u) {
        mgr->tvb.reserved_blocks = 0u;
    }

    /* Ban offending user context so it cannot immediately re-hang the GPU */
    if (hung_ctx >= AGX_UAT_USER_CONTEXT_MIN && hung_ctx < AGX_UAT_MAX_CONTEXTS) {
        mgr->tdr.banned_context_mask |= (1ULL << hung_ctx);
    }

    /* Advance WDDM MonitoredFence watermark so Windows never deadlocks/BSODs */
    agx_fw_advance_fence_watermark(mgr);

    /* Phase 3: RESETTING_FW (re-sync affected ring pointers & resume gfx-asc) */
    mgr->tdr.state = AGX_TDR_RESETTING_FW;
    mgr->tdr.reset_epoch++;

    for (uint32_t c = 0u; c < (uint32_t)AGX_FW_CHAN_COUNT; ++c) {
        if (c == (uint32_t)AGX_FW_CHAN_FWCTRL ||
            (affected_channel_mask & (1u << c)) == 0u) {
            continue;
        }
        agx_fw_channel_ring_t *ch = &mgr->channels[c];
        if (!ch->initialized) {
            continue;
        }
        /* Re-align done pointer & stamp if no healthy jobs remain on this channel */
        bool has_remaining = false;
        for (uint32_t j = 0u; j < AGX_FW_MAX_INFLIGHT; ++j) {
            if (mgr->inflight[j].state == AGX_JOB_SUBMITTED &&
                mgr->inflight[j].channel == (agx_fw_channel_t)c) {
                has_remaining = true;
                break;
            }
        }
        if (!has_remaining) {
            ch->gpu_done_ptr = ch->cpu_wptr;
            ch->observed_stamp = ch->last_allocated_stamp;
            ch->first_run_pending = true;
            ch->doorbell_pending = false;
            ch->pending_doorbell_count = 0u;
            ch->active_inflight = 0u;
            if (ch->hw_gpu_done != NULL) {
                *ch->hw_gpu_done = ch->gpu_done_ptr;
            }
            if (ch->hw_stamp_ptr != NULL) {
                *ch->hw_stamp_ptr = ch->observed_stamp;
            }
        }
    }

    if (mgr->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
        (void)agx_fw_submit_fwctrl(mgr, AGX_FWCTRL_OP_RECOVER_ENGINE,
                                   0u, mgr->tdr.reset_epoch,
                                   (uint64_t)affected_channel_mask,
                                   NULL);
    }

    if (mgr->mmio.resume_firmware != NULL) {
        if (!mgr->mmio.resume_firmware(mgr->mmio.ctx, mgr->tdr.reset_epoch)) {
            mgr->tdr.state = AGX_TDR_FATAL_ADAPTER_REMOVED;
            if (out_aborted_count != NULL) {
                *out_aborted_count = aborted;
            }
            return AGX_FW_ERR_ADAPTER_REMOVED;
        }
    }

    /* Phase 4: RECOVERED -> HEALTHY (or ADAPTER_REMOVED if TDR storm exceeded) */
    mgr->tdr.tdr_count++;
    mgr->tdr.consecutive_tdr_count++;
    mgr->tdr.last_recovery_tick_ms = now_ms;
    mgr->tdr.state = AGX_TDR_RECOVERED;

    if (out_aborted_count != NULL) {
        *out_aborted_count = aborted;
    }

    if (mgr->tdr.consecutive_tdr_count >= mgr->max_consecutive_tdr) {
        mgr->tdr.state = AGX_TDR_FATAL_ADAPTER_REMOVED;
        return AGX_FW_ERR_ADAPTER_REMOVED;
    }

    mgr->tdr.state = AGX_TDR_HEALTHY;
    return AGX_FW_OK;
}

bool agx_fw_context_is_banned(const agx_fw_queue_mgr_t *mgr,
                              uint32_t context_id) {
    if (mgr == NULL || context_id >= AGX_UAT_MAX_CONTEXTS) {
        return false;
    }
    return (mgr->tdr.banned_context_mask & (1ULL << context_id)) != 0ULL;
}

void agx_fw_context_unban(agx_fw_queue_mgr_t *mgr, uint32_t context_id) {
    if (mgr == NULL || context_id >= AGX_UAT_MAX_CONTEXTS) {
        return;
    }
    mgr->tdr.banned_context_mask &= ~(1ULL << context_id);
}

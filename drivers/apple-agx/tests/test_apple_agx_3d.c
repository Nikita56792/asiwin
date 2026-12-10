/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Phase 3.5 Host Unit Tests for Apple AGX 3D Command Queue, TDR Recovery,
 * WDDM 3.0 DirectFlip / ProMotion VRR Swapchain, and D3D12->AGX2 Shader ABI
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agx_hw_profile.h"
#include "agx_power_governor.h"
#include "agx_uat_packer.h"
#include "dcp_color_blit.h"
#include "agx_fw_queue.h"
#include "agx_directflip.h"
#include "agx_shader_abi.h"
#include "agx_wddm_sched.h"
#include "agx_drm_uapi.h"
#include "agx_drm_bridge.h"
#include "agx_dwm_shaders.h"
#include "agx_d3d12_umd.h"
#include "../win/agx_kmdod.h"

static uint32_t g_tests_passed = 0u;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4u) << 32u);
}

/* ==========================================================================
 * Mock gfx-asc MMIO & TDR Platform Harness
 * ========================================================================== */
typedef struct mock_asc_mmio {
    bool     mailbox_full;
    bool     fail_quiesce;
    bool     fail_resume;
    uint32_t write64_count;
    uint32_t barrier_count;
    uint32_t quiesce_count;
    uint32_t resume_count;
    uint32_t last_quiesced_ctx;
    uint32_t last_quiesced_mask;
    uint32_t last_resume_epoch;
    uint64_t last_addrs[32];
    uint64_t last_vals[32];
} mock_asc_mmio_t;

static bool mock_asc_read32(void *ctx, uint64_t phys_addr, uint32_t *out_val) {
    (void)phys_addr;
    mock_asc_mmio_t *m = (mock_asc_mmio_t *)ctx;
    *out_val = m->mailbox_full ? AGX_ASC_MAILBOX_FULL_BIT : AGX_ASC_MAILBOX_EMPTY_BIT;
    return true;
}

static bool mock_asc_write64(void *ctx, uint64_t phys_addr, uint64_t val) {
    mock_asc_mmio_t *m = (mock_asc_mmio_t *)ctx;
    uint32_t idx = m->write64_count % 32u;
    m->last_addrs[idx] = phys_addr;
    m->last_vals[idx] = val;
    m->write64_count++;
    return true;
}

static void mock_asc_barrier(void *ctx) {
    mock_asc_mmio_t *m = (mock_asc_mmio_t *)ctx;
    m->barrier_count++;
}

static bool mock_asc_quiesce(void *ctx, uint32_t context_id, uint32_t channel_mask) {
    mock_asc_mmio_t *m = (mock_asc_mmio_t *)ctx;
    m->quiesce_count++;
    m->last_quiesced_ctx = context_id;
    m->last_quiesced_mask = channel_mask;
    return !m->fail_quiesce;
}

static bool mock_asc_resume(void *ctx, uint32_t reset_epoch) {
    mock_asc_mmio_t *m = (mock_asc_mmio_t *)ctx;
    m->resume_count++;
    m->last_resume_epoch = reset_epoch;
    return !m->fail_resume;
}

/* ==========================================================================
 * Test 1: Multi-Gen Firmware Command Queues, Monotone Stamps/Fences & Doorbell
 * ========================================================================== */
static void test_fw_queues_and_doorbell(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    const agx_hw_profile_t *g14g  = agx_hw_profile_by_id(AGX_PROFILE_G14G_T8112);
    CHECK(t6041 != NULL && g14g != NULL);

    mock_asc_mmio_t mock;
    memset(&mock, 0, sizeof(mock));
    agx_asc_mmio_ops_t ops = {
        .ctx             = &mock,
        .read32          = mock_asc_read32,
        .write32         = NULL,
        .write64         = mock_asc_write64,
        .memory_barrier  = mock_asc_barrier,
        .quiesce_pipes   = mock_asc_quiesce,
        .resume_firmware = mock_asc_resume
    };

    agx_fw_queue_mgr_t mgr;
    CHECK(agx_fw_queue_mgr_init(&mgr, t6041, &ops) == AGX_FW_OK);

    uint64_t ta_ring[16];
    uint64_t d3_ring[16];
    uint64_t cp_ring[16];
    uint8_t  fwctrl_ring[16 * AGX_FW_CTRL_MSG_SIZE];
    volatile uint32_t ta_wptr = 0u, ta_done = 0u, ta_stamp = 0u;
    volatile uint32_t d3_wptr = 0u, d3_done = 0u, d3_stamp = 0u;
    volatile uint32_t cp_wptr = 0u, cp_done = 0u, cp_stamp = 0u;

    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_TA,
                              0x100000000ULL, 0x100010000ULL, ta_ring, NULL,
                              16u, 1u, &ta_wptr, &ta_done, &ta_stamp) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_3D,
                              0x100020000ULL, 0x100030000ULL, d3_ring, NULL,
                              16u, 2u, &d3_wptr, &d3_done, &d3_stamp) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_COMPUTE,
                              0x100040000ULL, 0x100050000ULL, cp_ring, NULL,
                              16u, 3u, &cp_wptr, &cp_done, &cp_stamp) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_FWCTRL,
                              t6041->rtkit_private_vm_base + 0x10000ULL,
                              t6041->rtkit_private_vm_base + 0x20000ULL,
                              NULL, fwctrl_ring, 16u, 0u, NULL, NULL, NULL) == AGX_FW_OK);

    /* Submit fence 10 on TA (T6041 ascwrap-v6 A2I_SEND0=0x8800 / A2I_SEND1=0x8808) */
    agx_fw_work_desc_t w_ta = {
        .channel              = AGX_FW_CHAN_TA,
        .context_id           = 7u,
        .work_cmd_gpu_va      = 0x200000000ULL,
        .work_cmd_bytes       = 0x400u,
        .wddm_monitored_fence = 10ULL,
        .flags                = AGX_FW_WORK_FLAG_NEW_QUEUE | AGX_FW_WORK_FLAG_INIT_BM,
        .submit_tick_ms       = 100ULL,
        .timeout_ms           = 2000ULL
    };
    agx_fw_submit_receipt_t r_ta;
    CHECK(agx_fw_submit_work(&mgr, &w_ta, &r_ta) == AGX_FW_OK);
    CHECK(r_ta.hw_stamp == AGX_FW_STAMP_STRIDE);
    CHECK(r_ta.ring_slot_index == 0u && r_ta.new_cpu_wptr == 1u);
    CHECK(ta_ring[0] == 0x200000000ULL && ta_wptr == 1u);
    CHECK(AGX_ASC_V6_DOORBELL_OFF == AGX_ASC_INBOX1_OFF);
    CHECK(r_ta.doorbell_mmio_addr == 0x28A600000ULL + AGX_ASC_INBOX1_OFF);
    CHECK(mock.write64_count == 2u);
    CHECK(mock.last_addrs[0] == 0x28A600000ULL + AGX_ASC_INBOX0_OFF);
    CHECK(mock.last_addrs[1] == 0x28A600000ULL + AGX_ASC_INBOX1_OFF);
    CHECK(mock.last_vals[1] == (uint64_t)AGX_ASC_EP_DOORBELL);
    /* Verify 48-byte RunCommand header encodes G16X V15_X schema + chip_id 0x6041 */
    CHECK(get_le32(r_ta.run_msg + 0x00u) == (((uint32_t)AGX_FW_SCHEMA_V15_X << 16u) | AGX_FW_CHAN_TA));
    CHECK(get_le32(r_ta.run_msg + 0x20u) == 0x6041u);
    CHECK((get_le32(r_ta.run_msg + 0x14u) & 0x7u) == 0x7u); /* new_queue | multi_cluster | ascwrap_v6 */

    /* Non-monotone WDDM fence rejected */
    agx_fw_work_desc_t bad_fence = w_ta;
    bad_fence.wddm_monitored_fence = 10ULL;
    CHECK(agx_fw_submit_work(&mgr, &bad_fence, NULL) == AGX_FW_ERR_NON_MONOTONE_FENCE);

    /* Invalid context 0 rejected for 3D work */
    agx_fw_work_desc_t bad_ctx = w_ta;
    bad_ctx.context_id = 0u;
    bad_ctx.wddm_monitored_fence = 11ULL;
    CHECK(agx_fw_submit_work(&mgr, &bad_ctx, NULL) == AGX_FW_ERR_INVALID_CONTEXT);

    /* VA beyond 40-bit T6041 TTBR0 limit rejected */
    agx_fw_work_desc_t bad_va = w_ta;
    bad_va.work_cmd_gpu_va = (1ULL << 40u) + 0x1000ULL;
    bad_va.wddm_monitored_fence = 11ULL;
    CHECK(agx_fw_submit_work(&mgr, &bad_va, NULL) == AGX_FW_ERR_VA_OUT_OF_RANGE);

    /* Submit fence 11 (Compute), fence 12 (3D with TA barrier), fence 13 (Compute) */
    agx_fw_work_desc_t w_cp1 = {
        .channel              = AGX_FW_CHAN_COMPUTE,
        .context_id           = 7u,
        .work_cmd_gpu_va      = 0x200010000ULL,
        .work_cmd_bytes       = 0x200u,
        .wddm_monitored_fence = 11ULL,
        .submit_tick_ms       = 101ULL
    };
    agx_fw_work_desc_t w_3d = {
        .channel              = AGX_FW_CHAN_3D,
        .context_id           = 7u,
        .work_cmd_gpu_va      = 0x200020000ULL,
        .work_cmd_bytes       = 0x800u,
        .wddm_monitored_fence = 12ULL,
        .wait_channel         = AGX_FW_CHAN_TA,
        .wait_stamp           = r_ta.hw_stamp,
        .flags                = AGX_FW_WORK_FLAG_HAS_BARRIER | AGX_FW_WORK_FLAG_JOINED_TA_3D,
        .submit_tick_ms       = 102ULL
    };
    agx_fw_work_desc_t w_cp2 = w_cp1;
    w_cp2.work_cmd_gpu_va = 0x200014000ULL;
    w_cp2.wddm_monitored_fence = 13ULL;
    w_cp2.submit_tick_ms = 103ULL;

    agx_fw_submit_receipt_t r_cp1, r_3d, r_cp2;
    CHECK(agx_fw_submit_work(&mgr, &w_cp1, &r_cp1) == AGX_FW_OK);
    CHECK(agx_fw_submit_work(&mgr, &w_3d, &r_3d) == AGX_FW_OK);
    CHECK(agx_fw_submit_work(&mgr, &w_cp2, &r_cp2) == AGX_FW_OK);
    CHECK(r_cp1.hw_stamp == 0x100u && r_cp2.hw_stamp == 0x200u);
    CHECK(mgr.inflight_count == 4u);

    /* Out-of-order completion: Compute finishes both 11 & 13 before TA finishes 10 */
    cp_stamp = r_cp2.hw_stamp;
    cp_done  = r_cp2.new_cpu_wptr;
    agx_fw_completion_record_t recs[8];
    uint32_t n = agx_fw_poll_completions(&mgr, recs, 8u);
    CHECK(n == 2u);
    CHECK(mgr.completed_wddm_fence == 0ULL); /* Fence 10 still pending! */
    CHECK(mgr.inflight_count == 2u);

    /* Now TA finishes fence 10 -> watermark must jump to 11 (NOT 13 because 12 is pending) */
    ta_stamp = r_ta.hw_stamp;
    ta_done  = r_ta.new_cpu_wptr;
    n = agx_fw_poll_completions(&mgr, recs, 8u);
    CHECK(n == 1u && recs[0].wddm_monitored_fence == 10ULL && !recs[0].faulted);
    CHECK(mgr.completed_wddm_fence == 11ULL);

    /* Finally 3D finishes fence 12 -> watermark must jump to 13! */
    d3_stamp = r_3d.hw_stamp;
    d3_done  = r_3d.new_cpu_wptr;
    n = agx_fw_poll_completions(&mgr, recs, 8u);
    CHECK(n == 1u && recs[0].wddm_monitored_fence == 12ULL);
    CHECK(mgr.completed_wddm_fence == 13ULL);
    CHECK(mgr.inflight_count == 0u);
    CHECK(mgr.retired_ooo_count == 0u);

    /* FWCtrl UAT invalidation message */
    uint64_t fw_db = 0ULL;
    CHECK(agx_fw_submit_fwctrl(&mgr, AGX_FWCTRL_OP_INVALIDATE_UAT, 7u, 1u, 0x70000ULL, &fw_db) == AGX_FW_OK);
    CHECK(get_le32(fwctrl_ring + 0x00u) == (uint32_t)AGX_FWCTRL_OP_INVALIDATE_UAT);
    CHECK(get_le32(fwctrl_ring + 0x04u) == 7u);
    CHECK(get_le64(fwctrl_ring + 0x0Cu) == 0x70000ULL);

    /* Verify G14G (M2 T8112) uses legacy inbox0/inbox1 at 0x206408800 */
    mock_asc_mmio_t mock_g14;
    memset(&mock_g14, 0, sizeof(mock_g14));
    ops.ctx = &mock_g14;
    agx_fw_queue_mgr_t mgr_g14;
    CHECK(agx_fw_queue_mgr_init(&mgr_g14, g14g, &ops) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr_g14, AGX_FW_CHAN_TA,
                              0x100000000ULL, 0x100010000ULL, ta_ring, NULL,
                              4u, 1u, NULL, NULL, NULL) == AGX_FW_OK);
    agx_fw_submit_receipt_t r_g14;
    CHECK(agx_fw_submit_work(&mgr_g14, &w_ta, &r_g14) == AGX_FW_OK);
    CHECK(r_g14.doorbell_mmio_addr == 0x206400000ULL + AGX_ASC_INBOX0_OFF);
    CHECK(mock_g14.last_addrs[0] == 0x206400000ULL + AGX_ASC_INBOX0_OFF);
    CHECK(mock_g14.last_addrs[1] == 0x206400000ULL + AGX_ASC_INBOX1_OFF);

    /* Ring full check on capacity-4 ring (holds 3 entries before full) */
    w_ta.wddm_monitored_fence = 11ULL;
    CHECK(agx_fw_submit_work(&mgr_g14, &w_ta, NULL) == AGX_FW_OK);
    w_ta.wddm_monitored_fence = 12ULL;
    CHECK(agx_fw_submit_work(&mgr_g14, &w_ta, NULL) == AGX_FW_OK);
    w_ta.wddm_monitored_fence = 13ULL;
    CHECK(agx_fw_submit_work(&mgr_g14, &w_ta, NULL) == AGX_FW_ERR_RING_FULL);

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 2: GPU Hang Detection & TDR (Timeout Detection and Recovery)
 * ========================================================================== */
static void test_tdr_hang_recovery(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    mock_asc_mmio_t mock;
    memset(&mock, 0, sizeof(mock));
    agx_asc_mmio_ops_t ops = {
        .ctx             = &mock,
        .read32          = mock_asc_read32,
        .write64         = mock_asc_write64,
        .memory_barrier  = mock_asc_barrier,
        .quiesce_pipes   = mock_asc_quiesce,
        .resume_firmware = mock_asc_resume
    };

    agx_fw_queue_mgr_t mgr;
    CHECK(agx_fw_queue_mgr_init(&mgr, t6041, &ops) == AGX_FW_OK);

    uint8_t fwctrl_ring[32 * AGX_FW_CTRL_MSG_SIZE];
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_TA,
                              0x100000000ULL, 0x100010000ULL, NULL, NULL,
                              16u, 1u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_3D,
                              0x100020000ULL, 0x100030000ULL, NULL, NULL,
                              16u, 2u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_COMPUTE,
                              0x100040000ULL, 0x100050000ULL, NULL, NULL,
                              16u, 3u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_FWCTRL,
                              t6041->rtkit_private_vm_base + 0x10000ULL,
                              t6041->rtkit_private_vm_base + 0x20000ULL,
                              NULL, fwctrl_ring, 32u, 0u, NULL, NULL, NULL) == AGX_FW_OK);

    /* Context 9 submits hung TA + 3D jobs at t=1000ms; Context 5 submits healthy Compute job at t=1500ms */
    agx_fw_work_desc_t bad_ta = {
        .channel = AGX_FW_CHAN_TA, .context_id = 9u,
        .work_cmd_gpu_va = 0x200000000ULL, .work_cmd_bytes = 0x400u,
        .wddm_monitored_fence = 100ULL, .submit_tick_ms = 1000ULL, .timeout_ms = 2000ULL
    };
    agx_fw_work_desc_t bad_3d = {
        .channel = AGX_FW_CHAN_3D, .context_id = 9u,
        .work_cmd_gpu_va = 0x200010000ULL, .work_cmd_bytes = 0x400u,
        .wddm_monitored_fence = 101ULL, .submit_tick_ms = 1000ULL, .timeout_ms = 2000ULL
    };
    agx_fw_work_desc_t good_cp = {
        .channel = AGX_FW_CHAN_COMPUTE, .context_id = 5u,
        .work_cmd_gpu_va = 0x200020000ULL, .work_cmd_bytes = 0x400u,
        .wddm_monitored_fence = 102ULL, .submit_tick_ms = 1500ULL, .timeout_ms = 2000ULL
    };
    agx_fw_submit_receipt_t r_cp;
    CHECK(agx_fw_submit_work(&mgr, &bad_ta, NULL) == AGX_FW_OK);
    CHECK(agx_fw_submit_work(&mgr, &bad_3d, NULL) == AGX_FW_OK);
    CHECK(agx_fw_submit_work(&mgr, &good_cp, &r_cp) == AGX_FW_OK);

    /* Clock regression (t=500ms < 1000ms) and before timeout (t=2999ms) must NOT trigger hang */
    CHECK(!agx_fw_check_hang(&mgr, 500ULL, NULL, NULL, NULL));
    CHECK(!agx_fw_check_hang(&mgr, 2999ULL, NULL, NULL, NULL));
    CHECK(mgr.tdr.state == AGX_TDR_HEALTHY);

    /* At t=3000ms, Context 9 hits 2000ms WDDM TDR threshold */
    uint32_t hung_ctx = 0u;
    agx_fw_channel_t hung_ch = AGX_FW_CHAN_COUNT;
    uint64_t hung_fence = 0ULL;
    CHECK(agx_fw_check_hang(&mgr, 3000ULL, &hung_ctx, &hung_ch, &hung_fence));
    CHECK(hung_ctx == 9u && hung_ch == AGX_FW_CHAN_TA && hung_fence == 100ULL);
    CHECK(mgr.tdr.state == AGX_TDR_HANG_DETECTED);

    /* Submissions blocked while TDR recovery is pending */
    agx_fw_work_desc_t blocked = good_cp;
    blocked.wddm_monitored_fence = 103ULL;
    CHECK(agx_fw_submit_work(&mgr, &blocked, NULL) == AGX_FW_ERR_HUNG_OR_RESETTING);

    /* Execute context-isolated TDR recovery */
    agx_fw_completion_record_t aborted[8];
    uint32_t aborted_n = 0u;
    CHECK(agx_fw_tdr_recover(&mgr, 3005ULL, false, aborted, 8u, &aborted_n) == AGX_FW_OK);
    CHECK(aborted_n == 2u);
    CHECK(aborted[0].faulted && aborted[1].faulted);
    CHECK(aborted[0].context_id == 9u && aborted[1].context_id == 9u);
    CHECK(mgr.tdr.state == AGX_TDR_HEALTHY);
    CHECK(mgr.tdr.tdr_count == 1u && mgr.tdr.reset_epoch == 1u);
    CHECK(mock.quiesce_count == 1u && mock.last_quiesced_ctx == 9u);
    CHECK(mock.resume_count == 1u && mock.last_resume_epoch == 1u);
    /* FWCtrl received CANCEL_CONTEXT and RECOVER_ENGINE */
    CHECK(get_le32(fwctrl_ring + 0x00u) == (uint32_t)AGX_FWCTRL_OP_CANCEL_CONTEXT);
    CHECK(get_le32(fwctrl_ring + AGX_FW_CTRL_MSG_SIZE + 0x00u) == (uint32_t)AGX_FWCTRL_OP_RECOVER_ENGINE);

    /* WDDM MonitoredFence advanced past Context 9's aborted fences (100 & 101) without deadlock! */
    CHECK(mgr.completed_wddm_fence == 101ULL);
    /* Context 9 is banned; Context 5's job is still intact and completes normally! */
    CHECK(agx_fw_context_is_banned(&mgr, 9u));
    bad_ta.wddm_monitored_fence = 104ULL;
    CHECK(agx_fw_submit_work(&mgr, &bad_ta, NULL) == AGX_FW_ERR_CONTEXT_BANNED);

    CHECK(agx_fw_notify_hw_progress(&mgr, AGX_FW_CHAN_COMPUTE,
                                    r_cp.hw_stamp, r_cp.new_cpu_wptr) == AGX_FW_OK);
    agx_fw_completion_record_t ok_rec[4];
    CHECK(agx_fw_poll_completions(&mgr, ok_rec, 4u) == 1u);
    CHECK(ok_rec[0].wddm_monitored_fence == 102ULL && !ok_rec[0].faulted);
    CHECK(mgr.completed_wddm_fence == 102ULL);
    CHECK(mgr.tdr.consecutive_tdr_count == 0u); /* Forward progress reset TDR storm counter */

    /* Verify consecutive TDR storm budget gracefully enters FATAL_ADAPTER_REMOVED (no BSOD) */
    for (uint32_t i = 0u; i < AGX_FW_MAX_CONSECUTIVE_TDR; ++i) {
        CHECK(agx_fw_report_fw_event(&mgr, AGX_FW_EVENT_FAULT, AGX_FW_CHAN_3D,
                                     10u + i, 5000ULL + i * 10ULL) == AGX_FW_OK);
        agx_fw_status_t st = agx_fw_tdr_recover(&mgr, 5005ULL + i * 10ULL, true, NULL, 0u, NULL);
        if (i + 1u < AGX_FW_MAX_CONSECUTIVE_TDR) {
            CHECK(st == AGX_FW_OK);
        } else {
            CHECK(st == AGX_FW_ERR_ADAPTER_REMOVED);
            CHECK(mgr.tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED);
        }
    }
    good_cp.wddm_monitored_fence = 200ULL;
    CHECK(agx_fw_submit_work(&mgr, &good_cp, NULL) == AGX_FW_ERR_ADAPTER_REMOVED);

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 3: DirectFlip Triple-Buffer Swapchain, ProMotion VRR & BGRA8 Fallback
 * ========================================================================== */
typedef struct mock_dcp_scanout {
    uint32_t flip_commits;
    uint32_t vrr_programs;
    uint64_t last_pa;
    uint64_t last_gpu_va;
    bool     last_tearing;
    uint32_t last_vrr_hz;
    uint64_t last_vrr_period_ns;
} mock_dcp_scanout_t;

static bool mock_dcp_commit_flip(void *ctx,
                                 uint64_t phys_addr,
                                 uint64_t gpu_va,
                                 uint32_t width,
                                 uint32_t height,
                                 uint32_t stride_bytes,
                                 dcp_pixel_format_t format,
                                 bool immediate_tearing,
                                 uint64_t vrr_frame_period_ns,
                                 uint32_t *out_swap_id) {
    (void)width;
    (void)height;
    (void)stride_bytes;
    (void)format;
    mock_dcp_scanout_t *d = (mock_dcp_scanout_t *)ctx;
    d->flip_commits++;
    d->last_pa = phys_addr;
    d->last_gpu_va = gpu_va;
    d->last_tearing = immediate_tearing;
    d->last_vrr_period_ns = vrr_frame_period_ns;
    if (out_swap_id != NULL) {
        *out_swap_id = 1000u + d->flip_commits;
    }
    return true;
}

static bool mock_dcp_set_vrr(void *ctx, uint32_t target_hz, uint64_t frame_period_ns) {
    mock_dcp_scanout_t *d = (mock_dcp_scanout_t *)ctx;
    d->vrr_programs++;
    d->last_vrr_hz = target_hz;
    d->last_vrr_period_ns = frame_period_ns;
    return true;
}

static void test_directflip_and_promotion_vrr(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    const uint32_t W = 64u, H = 32u, STRIDE = W * 4u;
    uint32_t *panel_shadow_fb = calloc((size_t)W * H, sizeof(uint32_t));
    uint32_t *bgra8_src_fb    = calloc((size_t)W * H, sizeof(uint32_t));
    CHECK(panel_shadow_fb != NULL && bgra8_src_fb != NULL);

    mock_dcp_scanout_t dcp;
    memset(&dcp, 0, sizeof(dcp));
    agx_dcp_scanout_ops_t dcp_ops = {
        .ctx            = &dcp,
        .commit_flip    = mock_dcp_commit_flip,
        .set_vrr_period = mock_dcp_set_vrr
    };

    agx_df_panel_config_t panel = {
        .width              = W,
        .height             = H,
        .stride_bytes       = STRIDE,
        .native_format      = DCP_FMT_X2R10G10B10,
        .min_refresh_hz     = AGX_DF_PROMOTION_MIN_HZ,
        .max_refresh_hz     = AGX_DF_PROMOTION_MAX_HZ,
        .initial_refresh_hz = 120u,
        .vrr_enabled        = true,
        .tearing_supported  = true,
        .directflip_enabled = true,
        .required_pa_align  = AGX_DF_DCP_POOL_PA_ALIGN,
        .fallback_panel_dst = {
            .base         = panel_shadow_fb,
            .width        = W,
            .height       = H,
            .stride_bytes = STRIDE,
            .format       = DCP_FMT_X2R10G10B10
        }
    };

    agx_directflip_swapchain_t sc;
    CHECK(agx_df_swapchain_init(&sc, t6041, &panel, &dcp_ops, AGX_DF_TRIPLE_BUFFERS) == AGX_DF_OK);
    CHECK(sc.current_vrr_hz == 120u);
    CHECK(sc.current_frame_period_ns == AGX_DF_NS_PER_SECOND / 120ULL);

    /* Register 3 native 10-bit X2R10G10B10 buffers with 42-bit PAs (>1 TiB on M4 Max) */
    for (uint32_t i = 0u; i < 3u; ++i) {
        agx_df_surface_desc_t surf = {
            .gpu_va       = 0x300000000ULL + (uint64_t)i * 0x1000000ULL,
            .phys_addr    = 0x10BD0000000ULL + (uint64_t)i * 0x1000000ULL,
            .cpu_ptr      = NULL,
            .width        = W,
            .height       = H,
            .stride_bytes = STRIDE,
            .size_bytes   = (uint64_t)STRIDE * H,
            .format       = DCP_FMT_X2R10G10B10
        };
        CHECK(agx_df_register_buffer(&sc, i, &surf) == AGX_DF_OK);
    }

    /* Triple-buffered DirectFlip / Independent Flip cadence */
    uint32_t b0 = 99u, b1 = 99u, b2 = 99u;
    CHECK(agx_df_acquire_next_buffer(&sc, &b0) == AGX_DF_OK && b0 == 0u);
    agx_df_present_req_t req0 = {
        .buffer_index = b0, .render_fence = 10ULL, .completed_gpu_fence = 10ULL,
        .present_timestamp_ns = 1000000ULL, .sync_interval = 1u, .allow_tearing = false
    };
    agx_df_present_result_t res0;
    CHECK(agx_df_present(&sc, &req0, &res0) == AGX_DF_OK);
    CHECK(res0.path_taken == AGX_DF_PATH_INDEPENDENT_FLIP);
    CHECK(res0.fallback_reason == AGX_DF_FALLBACK_NONE);
    CHECK(res0.committed_immediately && dcp.flip_commits == 1u);
    CHECK(sc.buffers[0].state == AGX_DF_BUF_SCANOUT_PENDING);

    /* VSync 1 latches buf 0 */
    uint64_t latched_id = 0ULL;
    CHECK(agx_df_on_vsync(&sc, 9333333ULL, 10ULL, &latched_id) == AGX_DF_OK);
    CHECK(latched_id == res0.present_id);
    CHECK(sc.buffers[0].state == AGX_DF_BUF_SCANNING_OUT);
    CHECK(sc.stats.last_latch_latency_ns == 8333333ULL);

    /* Present buf 1 (fence ready -> SCANOUT_PENDING) & buf 2 (fence 50 NOT ready -> QUEUED) */
    CHECK(agx_df_acquire_next_buffer(&sc, &b1) == AGX_DF_OK && b1 == 1u);
    CHECK(agx_df_acquire_next_buffer(&sc, &b2) == AGX_DF_OK && b2 == 2u);
    CHECK(agx_df_acquire_next_buffer(&sc, &b2) == AGX_DF_ERR_NO_FREE_BUFFER);

    agx_df_present_req_t req1 = {
        .buffer_index = 1u, .render_fence = 20ULL, .completed_gpu_fence = 20ULL,
        .present_timestamp_ns = 11000000ULL, .sync_interval = 1u, .allow_tearing = false
    };
    agx_df_present_req_t req2 = {
        .buffer_index = 2u, .render_fence = 50ULL, .completed_gpu_fence = 20ULL,
        .present_timestamp_ns = 12000000ULL, .sync_interval = 1u, .allow_tearing = false
    };
    agx_df_present_result_t res1, res2;
    CHECK(agx_df_present(&sc, &req1, &res1) == AGX_DF_OK);
    CHECK(agx_df_present(&sc, &req2, &res2) == AGX_DF_OK);
    CHECK(sc.buffers[1].state == AGX_DF_BUF_SCANOUT_PENDING);
    CHECK(sc.buffers[2].state == AGX_DF_BUF_QUEUED);

    /* VSync 2 with GPU fence=40: buf 1 latches, buf 0 freed, buf 2 STILL queued (needs 50) */
    CHECK(agx_df_on_vsync(&sc, 17666666ULL, 40ULL, &latched_id) == AGX_DF_OK);
    CHECK(latched_id == res1.present_id);
    CHECK(sc.buffers[1].state == AGX_DF_BUF_SCANNING_OUT);
    CHECK(sc.buffers[0].state == AGX_DF_BUF_FREE);
    CHECK(sc.buffers[2].state == AGX_DF_BUF_QUEUED);
    CHECK(sc.stats.last_vsync_interval_ns == 8333333ULL);

    /* VSync 3 with GPU fence=50: buf 2 now fence-ready -> armed as SCANOUT_PENDING */
    CHECK(agx_df_on_vsync(&sc, 26000000ULL, 50ULL, &latched_id) == AGX_DF_OK);
    CHECK(sc.buffers[2].state == AGX_DF_BUF_SCANOUT_PENDING);
    /* VSync 4 latches buf 2 and frees buf 1 */
    CHECK(agx_df_on_vsync(&sc, 34333333ULL, 50ULL, &latched_id) == AGX_DF_OK);
    CHECK(latched_id == res2.present_id);
    CHECK(sc.buffers[2].state == AGX_DF_BUF_SCANNING_OUT);
    CHECK(sc.buffers[1].state == AGX_DF_BUF_FREE);

    /* Immediate tearing flip (sync_interval=0, allow_tearing=true) */
    CHECK(agx_df_acquire_next_buffer(&sc, &b0) == AGX_DF_OK);
    agx_df_present_req_t req_tear = {
        .buffer_index = b0, .render_fence = 60ULL, .completed_gpu_fence = 60ULL,
        .present_timestamp_ns = 36000000ULL, .sync_interval = 0u, .allow_tearing = true
    };
    agx_df_present_result_t res_tear;
    CHECK(agx_df_present(&sc, &req_tear, &res_tear) == AGX_DF_OK);
    CHECK(res_tear.committed_immediately && dcp.last_tearing);
    CHECK(sc.buffers[b0].state == AGX_DF_BUF_SCANNING_OUT);
    CHECK(sc.buffers[2].state == AGX_DF_BUF_FREE);
    CHECK(sc.stats.tearing_flips == 1u);

    /* ProMotion 24-120 Hz VRR clamping & adaptive frame-time pacing */
    uint32_t hz = 0u;
    uint64_t period = 0ULL;
    CHECK(agx_df_set_vrr_target_hz(&sc, 10u, &hz, &period) == AGX_DF_OK);
    CHECK(hz == 24u && period == AGX_DF_NS_PER_SECOND / 24ULL);
    CHECK(agx_df_set_vrr_target_hz(&sc, 240u, &hz, &period) == AGX_DF_OK);
    CHECK(hz == 120u && period == AGX_DF_NS_PER_SECOND / 120ULL);
    CHECK(agx_df_adapt_vrr_from_frametime(&sc, 16666667ULL, &hz) == AGX_DF_OK && hz == 60u);
    CHECK(agx_df_adapt_vrr_from_frametime(&sc, 20833333ULL, &hz) == AGX_DF_OK && hz == 48u);
    CHECK(agx_df_adapt_vrr_from_frametime(&sc, 50000000ULL, &hz) == AGX_DF_OK && hz == 24u);
    CHECK(agx_df_adapt_vrr_from_frametime(&sc, 4000000ULL, &hz) == AGX_DF_OK && hz == 120u);

    /* Automatic KMDOD dcp_color_blit fallback when surface is BGRA8 on X2R10G10B10 panel */
    const uint32_t test_bgra = 0x00FF8040u;
    for (uint32_t i = 0u; i < W * H; ++i) {
        bgra8_src_fb[i] = test_bgra;
    }
    agx_df_surface_desc_t bgra_surf = {
        .gpu_va       = 0x310000000ULL,
        .phys_addr    = 0x10BE0000000ULL,
        .cpu_ptr      = bgra8_src_fb,
        .width        = W,
        .height       = H,
        .stride_bytes = STRIDE,
        .size_bytes   = (uint64_t)STRIDE * H,
        .format       = DCP_FMT_B8G8R8X8
    };
    agx_df_fallback_reason_t reason = AGX_DF_FALLBACK_NONE;
    CHECK(!agx_df_can_directflip(&sc, &bgra_surf, &reason));
    CHECK(reason == AGX_DF_FALLBACK_FORMAT_BGRA8);

    /* Re-register FREE slot 1 with BGRA8 surface and present with dirty rect */
    CHECK(agx_df_register_buffer(&sc, 1u, &bgra_surf) == AGX_DF_OK);
    dcp_rect_t dirty = { 8u, 4u, 24u, 12u };
    agx_df_present_req_t req_fb = {
        .buffer_index = 1u, .render_fence = 70ULL, .completed_gpu_fence = 70ULL,
        .present_timestamp_ns = 40000000ULL, .sync_interval = 1u,
        .dirty_rects = &dirty, .dirty_rect_count = 1u
    };
    agx_df_present_result_t res_fb;
    CHECK(agx_df_present(&sc, &req_fb, &res_fb) == AGX_DF_OK);
    CHECK(res_fb.path_taken == AGX_DF_PATH_KMDOD_BLIT_FALLBACK);
    CHECK(res_fb.fallback_reason == AGX_DF_FALLBACK_FORMAT_BGRA8);
    CHECK(res_fb.blit_stats.pixels_blitted == 16ULL * 8ULL);
    CHECK(sc.stats.kmdod_blit_fallbacks == 1u);
    /* Verify exact 10-bit conversion inside dirty rect & untouched pixels outside */
    const uint32_t expected_10bit = dcp_bgra8_to_x2r10g10b10_pixel(test_bgra);
    CHECK(panel_shadow_fb[4u * W + 8u] == expected_10bit);
    CHECK(panel_shadow_fb[11u * W + 23u] == expected_10bit);
    CHECK(panel_shadow_fb[0u] == 0u);

    /* Misaligned PA & dimension mismatch fallback detection */
    agx_df_surface_desc_t bad_pa = bgra_surf;
    bad_pa.format = DCP_FMT_X2R10G10B10;
    bad_pa.phys_addr += 0x4000ULL; /* Not 64 KiB aligned */
    CHECK(!agx_df_can_directflip(&sc, &bad_pa, &reason) && reason == AGX_DF_FALLBACK_PA_MISALIGNED);
    agx_df_surface_desc_t bad_dim = bgra_surf;
    bad_dim.format = DCP_FMT_X2R10G10B10;
    bad_dim.width = W / 2u;
    CHECK(!agx_df_can_directflip(&sc, &bad_dim, &reason) && reason == AGX_DF_FALLBACK_DIMENSION_MISMATCH);

    free(bgra8_src_fb);
    free(panel_shadow_fb);
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 4: D3D12->AGX2 Shader ABI (Feature Gating, Root Sig -> USC, PSO Key)
 * ========================================================================== */
static void test_shader_abi_and_pso_keys(void) {
    const agx_hw_profile_t *g13  = agx_hw_profile_by_id(AGX_PROFILE_G13G_T8103);
    const agx_hw_profile_t *g14  = agx_hw_profile_by_id(AGX_PROFILE_G14C_T6021);
    const agx_hw_profile_t *g16x = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(g13 != NULL && g14 != NULL && g16x != NULL);

    /* 4a. Feature-level & Shader Model gating */
    agx_shader_caps_t c13, c14, c16;
    CHECK(agx_shader_query_caps(g13, &c13));
    CHECK(agx_shader_query_caps(g14, &c14));
    CHECK(agx_shader_query_caps(g16x, &c16));

    /* G13: D3D12 FL 12_1 + SM 6.5 (no 64-bit atomics) */
    CHECK(c13.d3d12_feature_level == AGX_D3D_FEATURE_LEVEL_12_1);
    CHECK(c13.max_sm_major == 6u && c13.max_sm_minor == 5u);
    CHECK(!c13.supports_64bit_atomics && !c13.supports_dynamic_resources);
    CHECK(c13.wave_lane_count == 32u && c13.resource_binding_tier == 3u);

    /* G14: D3D12 FL 12_1 + SM 6.6 with 64-bit atomics */
    CHECK(c14.d3d12_feature_level == AGX_D3D_FEATURE_LEVEL_12_1);
    CHECK(c14.max_sm_major == 6u && c14.max_sm_minor == 6u);
    CHECK(c14.supports_64bit_atomics && c14.supports_dynamic_resources);
    CHECK(!c14.supports_hw_raytracing && !c14.supports_mesh_shaders);

    /* G16X: D3D12 FL 12_1 + SM 6.6 + 64-bit atomics + dynamic caching + RT + mesh */
    CHECK(c16.d3d12_feature_level == AGX_D3D_FEATURE_LEVEL_12_1);
    CHECK(c16.max_sm_major == 6u && c16.max_sm_minor == 6u);
    CHECK(c16.supports_64bit_atomics && c16.supports_dynamic_resources);
    CHECK(c16.supports_dynamic_caching && c16.supports_hw_raytracing && c16.supports_mesh_shaders);

    /* 4b. Binary shader validation & integrity check */
    uint8_t usc_code[64];
    for (uint32_t i = 0u; i < sizeof(usc_code); ++i) {
        usc_code[i] = (uint8_t)(0xA5u ^ (i * 13u));
    }
    const uint64_t code_hash = agx_shader_fnv1a64(usc_code, sizeof(usc_code));

    agx_shader_blob_header_t hdr = {
        .magic                 = AGX_SHADER_ABI_MAGIC,
        .abi_version           = AGX_SHADER_ABI_VERSION,
        .stage                 = AGX_STAGE_COMPUTE,
        .isa_target            = AGX_ISA_G13,
        .sm_major              = 6u,
        .sm_minor              = 5u,
        .feature_flags         = AGX_SHADER_FLAG_USES_WAVE_OPS,
        .usc_code_offset       = 64u,
        .usc_code_size         = sizeof(usc_code),
        .usc_entry_offset      = 0u,
        .gpr_half_count        = 64u,
        .uniform_half_regs     = 48u,
        .threadgroup_mem_bytes = 4096u,
        .source_digest_lo      = 0x1122334455667788ULL,
        .source_digest_hi      = 0x99AABBCCDDEEFF00ULL,
        .payload_checksum      = code_hash
    };
    const size_t blob_bytes = 64u + sizeof(usc_code);

    /* SM 6.5 shader passes on G13, G14, and G16X */
    CHECK(agx_shader_validate_binary(g13, &hdr, usc_code, blob_bytes) == AGX_SABI_OK);
    CHECK(agx_shader_validate_binary(g14, &hdr, usc_code, blob_bytes) == AGX_SABI_OK);
    CHECK(agx_shader_validate_binary(g16x, &hdr, usc_code, blob_bytes) == AGX_SABI_OK);

    /* SM 6.6 + 64-bit atomics shader rejected on G13, accepted on G14 & G16X */
    agx_shader_blob_header_t hdr_sm66 = hdr;
    hdr_sm66.isa_target = AGX_ISA_G14;
    hdr_sm66.sm_minor = 6u;
    hdr_sm66.feature_flags |= AGX_SHADER_FLAG_USES_64BIT_ATOMICS |
                              AGX_SHADER_FLAG_USES_DYNAMIC_RESOURCES;
    CHECK(agx_shader_validate_binary(g13, &hdr_sm66, usc_code, blob_bytes) == AGX_SABI_ERR_UNSUPPORTED_ISA);
    hdr_sm66.isa_target = AGX_ISA_G13;
    CHECK(agx_shader_validate_binary(g13, &hdr_sm66, usc_code, blob_bytes) == AGX_SABI_ERR_SM_NOT_SUPPORTED);
    CHECK(agx_shader_validate_binary(g14, &hdr_sm66, usc_code, blob_bytes) == AGX_SABI_OK);
    CHECK(agx_shader_validate_binary(g16x, &hdr_sm66, usc_code, blob_bytes) == AGX_SABI_OK);

    /* Mesh shader rejected on G13 & G14, accepted on G16X */
    agx_shader_blob_header_t hdr_mesh = hdr_sm66;
    hdr_mesh.stage = AGX_STAGE_MESH;
    hdr_mesh.isa_target = AGX_ISA_G16;
    hdr_mesh.feature_flags |= AGX_SHADER_FLAG_USES_MESH_SHADERS;
    CHECK(agx_shader_validate_binary(g14, &hdr_mesh, usc_code, blob_bytes) == AGX_SABI_ERR_UNSUPPORTED_ISA);
    hdr_mesh.isa_target = AGX_ISA_G14;
    CHECK(agx_shader_validate_binary(g14, &hdr_mesh, usc_code, blob_bytes) == AGX_SABI_ERR_FEATURE_NOT_SUPPORTED);
    CHECK(agx_shader_validate_binary(g16x, &hdr_mesh, usc_code, blob_bytes) == AGX_SABI_OK);

    /* Corrupted USC payload rejected */
    usc_code[7] ^= 0x01u;
    CHECK(agx_shader_validate_binary(g16x, &hdr, usc_code, blob_bytes) == AGX_SABI_ERR_CHECKSUM_MISMATCH);
    usc_code[7] ^= 0x01u;

    /* 4c. Root Signature -> USC Uniform Buffer & Bindless Heap Layout */
    agx_root_sig_desc_t rs;
    memset(&rs, 0, sizeof(rs));
    rs.flags = AGX_ROOT_SIG_FLAG_ALLOW_INPUT_ASSEMBLER |
               AGX_ROOT_SIG_FLAG_CBV_SRV_UAV_HEAP_DIRECT |
               AGX_ROOT_SIG_FLAG_SAMPLER_HEAP_DIRECT;
    rs.param_count = 4u;
    rs.params[0] = (agx_root_param_desc_t){
        .type = AGX_ROOT_PARAM_32BIT_CONSTANTS, .shader_register = 0u,
        .visibility_mask = AGX_STAGE_VIS_VS | AGX_STAGE_VIS_PS, .count = 3u
    };
    rs.params[1] = (agx_root_param_desc_t){
        .type = AGX_ROOT_PARAM_CBV, .shader_register = 1u,
        .visibility_mask = AGX_STAGE_VIS_ALL, .count = 1u
    };
    rs.params[2] = (agx_root_param_desc_t){
        .type = AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV, .shader_register = 0u,
        .visibility_mask = AGX_STAGE_VIS_PS, .count = 16u
    };
    rs.params[3] = (agx_root_param_desc_t){
        .type = AGX_ROOT_PARAM_DESC_TABLE_SAMPLER, .shader_register = 0u,
        .visibility_mask = AGX_STAGE_VIS_PS, .count = 4u
    };

    agx_usc_uniform_layout_t layout;
    /* SM 6.6 direct heap flags rejected on G13, accepted on G14 & G16X */
    CHECK(agx_root_sig_compile(g13, &rs, &layout) == AGX_SABI_ERR_FEATURE_NOT_SUPPORTED);
    CHECK(agx_root_sig_compile(g14, &rs, &layout) == AGX_SABI_OK);
    CHECK(agx_root_sig_compile(g16x, &rs, &layout) == AGX_SABI_OK);
    CHECK(layout.total_dwords_cost == 3u + 2u + 1u + 1u);
    CHECK(layout.slots[0].push_byte_offset == 32u); /* Starts right after 32B system header */
    CHECK(layout.slots[0].usc_half_reg == 16u);
    /* Slot 1 (64-bit CBV VA) must be 8-byte aligned (32 + 12 = 44 -> aligned to 48!) */
    CHECK(layout.slots[1].push_byte_offset == 48u);
    CHECK(layout.slots[1].usc_half_reg == 24u);
    CHECK(layout.slots[2].push_byte_offset == 56u);
    CHECK(layout.slots[3].push_byte_offset == 60u);
    CHECK(layout.total_push_bytes == 64u);
    CHECK(layout.total_usc_half_regs == 32u);

    /* Pack runtime uniform buffer & emit USC uniform preload words */
    agx_bindless_heap_binding_t heaps = {
        .cbv_srv_uav_heap_gpu_va = 0x500000000ULL,
        .cbv_srv_uav_heap_count  = 1024u,
        .sampler_heap_gpu_va     = 0x510000000ULL,
        .sampler_heap_count      = 128u,
        .root_push_buf_gpu_va    = 0x520000000ULL
    };
    uint32_t consts[3] = { 0x11112222u, 0x33334444u, 0x55556666u };
    agx_root_param_value_t vals[4];
    memset(vals, 0, sizeof(vals));
    vals[0].constants = consts;
    vals[0].constant_count = 3u;
    vals[1].gpu_va = 0x600001000ULL;
    vals[2].heap_descriptor_index = 12u; /* 12 * 64 = 768 */
    vals[3].heap_descriptor_index = 5u;  /* 5 * 32 = 160 */

    uint8_t push_buf[256];
    agx_usc_uniform_word_t usc_words[AGX_USC_MAX_UNIFORM_WORDS];
    uint32_t word_count = 0u;
    CHECK(agx_usc_pack_uniform_buffer(&layout, &heaps, vals, push_buf, sizeof(push_buf),
                                      usc_words, AGX_USC_MAX_UNIFORM_WORDS, &word_count) == AGX_SABI_OK);
    CHECK(word_count == 1u);
    CHECK(usc_words[0].start_half_reg == 0u && usc_words[0].size_half_regs == 32u);
    CHECK(usc_words[0].src_gpu_va == 0x520000000ULL);
    CHECK(get_le64(push_buf + 0x00u) == 0x500000000ULL);
    CHECK(get_le64(push_buf + 0x08u) == 0x510000000ULL);
    CHECK(get_le32(push_buf + 0x10u) == 1024u);
    CHECK(get_le32(push_buf + 0x14u) == 128u);
    CHECK(get_le64(push_buf + 0x18u) == layout.root_sig_hash);
    CHECK(get_le32(push_buf + 32u) == 0x11112222u);
    CHECK(get_le32(push_buf + 40u) == 0x55556666u);
    CHECK(get_le64(push_buf + 48u) == 0x600001000ULL);
    CHECK(get_le32(push_buf + 56u) == 12u * AGX_BINDLESS_TEX_DESC_STRIDE);
    CHECK(get_le32(push_buf + 60u) == 5u * AGX_BINDLESS_SAMPLER_DESC_STRIDE);

    /* Root signature exceeding 64-DWORD D3D12 limit rejected */
    agx_root_sig_desc_t big_rs;
    memset(&big_rs, 0, sizeof(big_rs));
    big_rs.param_count = 2u;
    big_rs.params[0] = (agx_root_param_desc_t){ .type = AGX_ROOT_PARAM_32BIT_CONSTANTS, .count = 64u };
    big_rs.params[1] = (agx_root_param_desc_t){ .type = AGX_ROOT_PARAM_CBV, .count = 1u };
    CHECK(agx_root_sig_compile(g16x, &big_rs, &layout) == AGX_SABI_ERR_ROOT_BUDGET_EXCEEDED);

    /* 4d. Deterministic 128-bit PSO Cache Key */
    agx_pso_desc_t pso_a;
    memset(&pso_a, 0, sizeof(pso_a));
    pso_a.is_compute = false;
    pso_a.stage_mask = AGX_STAGE_VIS_VS | AGX_STAGE_VIS_PS;
    pso_a.stage_digest_lo[AGX_STAGE_VERTEX] = 0x1111ULL;
    pso_a.stage_digest_hi[AGX_STAGE_VERTEX] = 0x2222ULL;
    pso_a.stage_digest_lo[AGX_STAGE_PIXEL]  = 0x3333ULL;
    pso_a.stage_digest_hi[AGX_STAGE_PIXEL]  = 0x4444ULL;
    pso_a.root_sig_hash = layout.root_sig_hash;
    pso_a.num_render_targets = 1u;
    pso_a.rtv_formats[0] = 24u; /* DXGI_FORMAT_R10G10B10A2_UNORM */
    pso_a.rtv_formats[1] = 0xDEADBEEFu; /* Unused garbage! Must be canonicalized */
    pso_a.sample_count = 1u;
    pso_a.sample_mask = 0xFFFFFFFFu;

    agx_pso_desc_t pso_b = pso_a;
    pso_b.rtv_formats[1] = 0u; /* Clean unused slot */
    pso_b.stage_digest_lo[AGX_STAGE_COMPUTE] = 0xCAFEBABEULL; /* Inactive stage */

    agx_pso_cache_key_t k_a, k_b, k_diff_fmt, k_diff_gen;
    CHECK(agx_pso_compute_cache_key(g16x, &pso_a, &k_a) == AGX_SABI_OK);
    CHECK(agx_pso_compute_cache_key(g16x, &pso_b, &k_b) == AGX_SABI_OK);
    CHECK(agx_pso_cache_key_equal(&k_a, &k_b));

    /* Changing active RTV format or target GPU generation MUST produce distinct key */
    pso_b.rtv_formats[0] = 87u; /* DXGI_FORMAT_B8G8R8A8_UNORM */
    CHECK(agx_pso_compute_cache_key(g16x, &pso_b, &k_diff_fmt) == AGX_SABI_OK);
    CHECK(!agx_pso_cache_key_equal(&k_a, &k_diff_fmt));
    CHECK(k_a.lo != k_diff_fmt.lo && k_a.hi != k_diff_fmt.hi);

    CHECK(agx_pso_compute_cache_key(g14, &pso_a, &k_diff_gen) == AGX_SABI_OK);
    CHECK(!agx_pso_cache_key_equal(&k_a, &k_diff_gen));

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 5: Deep Pipelined Multi-Queue Concurrency (TA+3D+Compute+Blit),
 *         Doorbell Coalescing, Cross-Channel Barriers & TVB Auto-Scaling
 * ========================================================================== */
static void test_pipelined_multiqueue_batching_and_tvb(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(t6041 != NULL);

    mock_asc_mmio_t mock;
    memset(&mock, 0, sizeof(mock));
    agx_asc_mmio_ops_t ops = {
        .ctx             = &mock,
        .read32          = mock_asc_read32,
        .write64         = mock_asc_write64,
        .memory_barrier  = mock_asc_barrier,
        .quiesce_pipes   = mock_asc_quiesce,
        .resume_firmware = mock_asc_resume
    };

    agx_fw_queue_mgr_t mgr;
    CHECK(agx_fw_queue_mgr_init(&mgr, t6041, &ops) == AGX_FW_OK);

    uint64_t ta_ring[256], d3_ring[256], cp_ring[256], bl_ring[256];
    uint8_t  fwctrl_ring[64 * AGX_FW_CTRL_MSG_SIZE];
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_TA,
                              0x100000000ULL, 0x100010000ULL, ta_ring, NULL,
                              256u, 1u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_3D,
                              0x100020000ULL, 0x100030000ULL, d3_ring, NULL,
                              256u, 2u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_COMPUTE,
                              0x100040000ULL, 0x100050000ULL, cp_ring, NULL,
                              256u, 3u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_BLIT,
                              0x100060000ULL, 0x100070000ULL, bl_ring, NULL,
                              256u, 4u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&mgr, AGX_FW_CHAN_FWCTRL,
                              t6041->rtkit_private_vm_base + 0x10000ULL,
                              t6041->rtkit_private_vm_base + 0x20000ULL,
                              NULL, fwctrl_ring, 64u, 0u, NULL, NULL, NULL) == AGX_FW_OK);

    /* 5a. Deep 8-frame pipelining: 128 concurrent in-flight submissions across 4 engines */
    uint64_t fence = 1ULL;
    uint32_t total_doorbells = 0u;
    for (uint32_t frame = 0u; frame < 8u; ++frame) {
        agx_fw_work_desc_t batch[16];
        agx_fw_submit_receipt_t receipts[16];
        memset(batch, 0, sizeof(batch));

        for (uint32_t k = 0u; k < 4u; ++k) {
            /* 4x TA, 4x 3D (w/ TA barrier), 4x Compute, 4x Blit per frame */
            const uint32_t idx_ta = k * 4u + 0u;
            const uint32_t idx_3d = k * 4u + 1u;
            const uint32_t idx_cp = k * 4u + 2u;
            const uint32_t idx_bl = k * 4u + 3u;

            const uint64_t f_ta = fence++;
            const uint64_t f_3d = fence++;
            const uint64_t f_cp = fence++;
            const uint64_t f_bl = fence++;

            batch[idx_ta] = (agx_fw_work_desc_t){
                .channel = AGX_FW_CHAN_TA, .context_id = 3u,
                .work_cmd_gpu_va = 0x200000000ULL + f_ta * 0x1000ULL,
                .work_cmd_bytes = 0x400u, .wddm_monitored_fence = f_ta,
                .submit_tick_ms = 1000ULL + frame * 8ULL
            };
            batch[idx_3d] = (agx_fw_work_desc_t){
                .channel = AGX_FW_CHAN_3D, .context_id = 3u,
                .work_cmd_gpu_va = 0x200000000ULL + f_3d * 0x1000ULL,
                .work_cmd_bytes = 0x400u, .wddm_monitored_fence = f_3d,
                .wait_channel = AGX_FW_CHAN_TA,
                .wait_stamp = (frame * 4u + k + 1u) * AGX_FW_STAMP_STRIDE,
                .flags = AGX_FW_WORK_FLAG_HAS_BARRIER | AGX_FW_WORK_FLAG_JOINED_TA_3D,
                .submit_tick_ms = 1000ULL + frame * 8ULL
            };
            batch[idx_cp] = (agx_fw_work_desc_t){
                .channel = AGX_FW_CHAN_COMPUTE, .context_id = 3u,
                .work_cmd_gpu_va = 0x200000000ULL + f_cp * 0x1000ULL,
                .work_cmd_bytes = 0x400u, .wddm_monitored_fence = f_cp,
                .submit_tick_ms = 1000ULL + frame * 8ULL
            };
            batch[idx_bl] = (agx_fw_work_desc_t){
                .channel = AGX_FW_CHAN_BLIT, .context_id = 3u,
                .work_cmd_gpu_va = 0x200000000ULL + f_bl * 0x1000ULL,
                .work_cmd_bytes = 0x400u, .wddm_monitored_fence = f_bl,
                .submit_tick_ms = 1000ULL + frame * 8ULL
            };
        }

        uint32_t rung = 0u;
        CHECK(agx_fw_submit_batch(&mgr, batch, 16u, receipts, &rung) == AGX_FW_OK);
        /* 16 commands across 4 channels => ONLY 4 coalesced ASC doorbells! */
        CHECK(rung == 4u);
        total_doorbells += rung;

        /* Verify cross-channel barrier encoded in 3D run_msg[+0x28..+0x2F] */
        CHECK(get_le32(receipts[1].run_msg + 0x28u) == ((uint32_t)AGX_FW_CHAN_TA | (1u << 31u)));
        CHECK(get_le32(receipts[1].run_msg + 0x2Cu) == receipts[0].hw_stamp);
    }

    CHECK(mgr.inflight_count == 128u);
    CHECK(total_doorbells == 32u); /* 32 doorbells instead of 128 (75% MMIO savings!) */
    CHECK(mgr.perf.coalesced_doorbells_saved == 96u);
    CHECK(mgr.perf.max_concurrent_channels == 4u);
    CHECK(mgr.perf.overlapped_submissions >= 120u);
    CHECK(mgr.perf.barrier_submissions == 32u);
    /* Single memory barrier per doorbell (no double-barrier overhead!) */
    CHECK(mock.barrier_count == 32u);

    /* Retire all 128 pipelined jobs cleanly without stall */
    CHECK(agx_fw_notify_hw_progress(&mgr, AGX_FW_CHAN_TA,
                                    mgr.channels[AGX_FW_CHAN_TA].last_allocated_stamp,
                                    mgr.channels[AGX_FW_CHAN_TA].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(&mgr, AGX_FW_CHAN_3D,
                                    mgr.channels[AGX_FW_CHAN_3D].last_allocated_stamp,
                                    mgr.channels[AGX_FW_CHAN_3D].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(&mgr, AGX_FW_CHAN_COMPUTE,
                                    mgr.channels[AGX_FW_CHAN_COMPUTE].last_allocated_stamp,
                                    mgr.channels[AGX_FW_CHAN_COMPUTE].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(&mgr, AGX_FW_CHAN_BLIT,
                                    mgr.channels[AGX_FW_CHAN_BLIT].last_allocated_stamp,
                                    mgr.channels[AGX_FW_CHAN_BLIT].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_poll_completions(&mgr, NULL, 0u) == 128u);
    CHECK(mgr.inflight_count == 0u);
    CHECK(mgr.completed_wddm_fence == 128ULL);

    /* 5b. TVB / Parameter Buffer auto-scaling prevents TBDR partial renders */
    const uint32_t init_tvb = mgr.tvb.allocated_blocks;
    CHECK(init_tvb == 1024u); /* 64 MiB initial on 40-core M4 Max */

    /* Heavy XDR 3456x2234 scene with 1.5M primitives crosses 75% watermark -> proactive grow! */
    uint32_t used_blocks = 0u;
    CHECK(agx_fw_tvb_reserve_for_scene(&mgr, 3456u, 2234u, 1500000u, &used_blocks) == AGX_FW_OK);
    CHECK(mgr.tvb.allocated_blocks > init_tvb);
    CHECK(mgr.tvb.proactive_grows == 1u);
    CHECK(mgr.tvb.partial_renders_avoided == 1u);
    CHECK(mgr.tvb.partial_renders_triggered == 0u);
    CHECK(get_le32(fwctrl_ring + 0x00u) == (uint32_t)AGX_FWCTRL_OP_GROW_TVB);
    agx_fw_tvb_release_scene(&mgr, used_blocks);
    CHECK(mgr.tvb.reserved_blocks == 0u);

    /* Reactive firmware GROW_TVB event also expands TVB cleanly */
    const uint32_t before_evt = mgr.tvb.allocated_blocks;
    CHECK(agx_fw_report_fw_event(&mgr, AGX_FW_EVENT_GROW_TVB, AGX_FW_CHAN_TA, 3u, 2000ULL) == AGX_FW_OK);
    CHECK(mgr.tvb.allocated_blocks == before_evt * 2u);
    CHECK(mgr.tvb.grow_events_handled == 1u);

    ++g_tests_passed;
}

/* ==========================================================================
 * Test 6: WDDM 3.1/3.2 Multi-Engine Topology, Hardware VSync / ScanLine
 *         (60/120 Hz ProMotion), MPO/DirectFlip, TDR & Clean D0/D3 Power
 * ========================================================================== */
static void test_wddm_vsync_multi_engine_mpo_power_and_tdr(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(t6041 != NULL);

    /* 6a. Multi-engine WDDM node topology: 3D + Async Compute + Copy/Blit */
    CHECK(agx_wddm_get_node_count() == AGX_WDDM_NODE_COUNT);
    agx_wddm_node_meta_t m0, m1, m2;
    CHECK(agx_wddm_get_node_metadata(AGX_WDDM_NODE_3D, &m0));
    CHECK(agx_wddm_get_node_metadata(AGX_WDDM_NODE_COMPUTE, &m1));
    CHECK(agx_wddm_get_node_metadata(AGX_WDDM_NODE_COPY, &m2));
    CHECK(!agx_wddm_get_node_metadata(AGX_WDDM_NODE_COUNT, &m0));
    CHECK(m0.engine_type == AGX_WDDM_ENGINE_3D && m0.primary_channel == AGX_FW_CHAN_3D);
    CHECK(m1.engine_type == AGX_WDDM_ENGINE_COMPUTE && m1.primary_channel == AGX_FW_CHAN_COMPUTE);
    CHECK(m2.engine_type == AGX_WDDM_ENGINE_COPY && m2.primary_channel == AGX_FW_CHAN_BLIT);
    CHECK(agx_wddm_node_to_fw_channel(AGX_WDDM_NODE_COPY) == AGX_FW_CHAN_BLIT);

    /* Wire up power governor, fw queue, DirectFlip swapchain & WDDM controller */
    agx_power_governor_t gov;
    CHECK(agx_power_gov_init(&gov, t6041, AGX_PWR_MODE_BALANCED));
    CHECK(agx_power_gov_apply_initdata(&gov, NULL));

    agx_fw_queue_mgr_t qmgr;
    CHECK(agx_fw_queue_mgr_init(&qmgr, t6041, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&qmgr, AGX_FW_CHAN_3D,
                              0x100020000ULL, 0x100030000ULL, NULL, NULL,
                              32u, 2u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(&qmgr, AGX_FW_CHAN_FWCTRL,
                              t6041->rtkit_private_vm_base + 0x10000ULL,
                              t6041->rtkit_private_vm_base + 0x20000ULL,
                              NULL, NULL, 32u, 0u, NULL, NULL, NULL) == AGX_FW_OK);

    agx_df_panel_config_t panel;
    memset(&panel, 0, sizeof(panel));
    panel.width              = 3456u;
    panel.height             = 2234u;
    panel.stride_bytes       = 3456u * 4u;
    panel.native_format      = DCP_FMT_X2R10G10B10;
    panel.min_refresh_hz     = 24u;
    panel.max_refresh_hz     = 120u;
    panel.initial_refresh_hz = 120u;
    panel.vrr_enabled        = true;
    panel.tearing_supported  = true;
    panel.directflip_enabled = true;

    agx_directflip_swapchain_t sc;
    CHECK(agx_df_swapchain_init(&sc, t6041, &panel, NULL, AGX_DF_TRIPLE_BUFFERS) == AGX_DF_OK);

    agx_wddm_adapter_ctrl_t ctrl;
    const uint64_t t0_ns = 1000000000ULL;
    CHECK(agx_wddm_ctrl_init(&ctrl, t6041, &gov, &qmgr, &sc,
                             3456u, 2234u, 120u, t0_ns));
    CHECK(ctrl.vsync.refresh_hz == 120u);
    CHECK(ctrl.vsync.period_ns == AGX_DF_NS_PER_SECOND / 120ULL);

    /* 6b. Hardware VSync Control & ScanLine progression (120 Hz ProMotion & 60 Hz) */
    bool in_vblank = false;
    uint32_t scanline = 0u;
    /* Halfway through 120 Hz frame (~4.166 ms) => active scanline near mid-screen */
    CHECK(agx_wddm_get_scanline(&ctrl, t0_ns + (ctrl.vsync.period_ns / 2ULL),
                                &in_vblank, &scanline));
    CHECK(!in_vblank && scanline > 1000u && scanline < 1300u);

    /* Near end of frame (98% of period) => inside vertical blanking porch */
    CHECK(agx_wddm_get_scanline(&ctrl, t0_ns + (ctrl.vsync.period_ns * 98ULL) / 100ULL,
                                &in_vblank, &scanline));
    CHECK(in_vblank && scanline == 0u);

    /* VSync disabled -> IRQ does not deliver CRTC_VSYNC notification */
    CHECK(!agx_wddm_process_vsync_irq(&ctrl, t0_ns + ctrl.vsync.period_ns, 0ULL, NULL));
    CHECK(ctrl.vsync.interrupts_delivered == 0u);

    /* Enable CRTC VSync interrupt -> delivers smooth 120 Hz / 60 Hz VSync notifications */
    CHECK(agx_wddm_control_interrupt(&ctrl, true, t0_ns + ctrl.vsync.period_ns));
    CHECK(agx_wddm_process_vsync_irq(&ctrl, t0_ns + ctrl.vsync.period_ns * 2ULL, 0ULL, NULL));
    CHECK(ctrl.vsync.interrupts_delivered == 1u);

    /* Switch smoothly to 60 Hz */
    CHECK(agx_wddm_set_refresh_hz(&ctrl, 60u, t0_ns + ctrl.vsync.period_ns * 2ULL));
    CHECK(ctrl.vsync.refresh_hz == 60u && sc.current_vrr_hz == 60u);

    /* 6c. Multi-Plane Overlay (MPO) / DirectFlip eligibility */
    agx_wddm_mpo_plane_t planes[2];
    memset(planes, 0, sizeof(planes));
    planes[0] = (agx_wddm_mpo_plane_t){
        .enabled = true, .src_width = 3456u, .src_height = 2234u,
        .dst_width = 3456u, .dst_height = 2234u,
        .format = DCP_FMT_X2R10G10B10, .phys_addr = 0x10C00000000ULL,
        .size_bytes = 3456ULL * 2234ULL * 4ULL
    };
    planes[1] = (agx_wddm_mpo_plane_t){
        .enabled = true, .src_width = 1280u, .src_height = 720u,
        .dst_width = 1920u, .dst_height = 1080u, /* 1.5x scale (within 2x limit) */
        .format = DCP_FMT_B8G8R8X8, .phys_addr = 0x10C04000000ULL,
        .size_bytes = 1280ULL * 720ULL * 4ULL, .alpha_blend = true
    };
    bool mpo_ok = false;
    CHECK(agx_wddm_check_mpo(&ctrl, planes, 2u, &mpo_ok) && mpo_ok);

    /* Misaligned overlay PA or >2x scaling rejected cleanly */
    planes[1].phys_addr += 0x1000ULL;
    CHECK(agx_wddm_check_mpo(&ctrl, planes, 2u, &mpo_ok) && !mpo_ok);
    planes[1].phys_addr -= 0x1000ULL;
    planes[1].dst_width = 3000u; /* > 2x of 1280 */
    CHECK(agx_wddm_check_mpo(&ctrl, planes, 2u, &mpo_ok) && !mpo_ok);

    /* 6d. TDR ResetFromTimeout + RestartFromTimeout restores full P-max capability */
    agx_fw_work_desc_t hung_job = {
        .channel = AGX_FW_CHAN_3D, .context_id = 4u,
        .work_cmd_gpu_va = 0x200000000ULL, .work_cmd_bytes = 0x400u,
        .wddm_monitored_fence = 500ULL, .submit_tick_ms = 1000ULL, .timeout_ms = 2000ULL
    };
    CHECK(agx_fw_submit_work(&qmgr, &hung_job, NULL) == AGX_FW_OK);
    uint32_t aborted_n = 0u;
    CHECK(agx_wddm_reset_from_timeout(&ctrl, 3500ULL, false, NULL, 0u, &aborted_n) == AGX_FW_OK);
    CHECK(ctrl.tdr_reset_in_progress && aborted_n == 1u);
    CHECK(qmgr.completed_wddm_fence == 500ULL);
    CHECK(agx_wddm_restart_from_timeout(&ctrl, 3510ULL, t0_ns + 50000000ULL));
    CHECK(!ctrl.tdr_reset_in_progress && ctrl.tdr_restarts_completed == 1u);
    CHECK(gov.initdata_applied && gov.ceiling_pstate == t6041->power.max_pstate);

    /* 6e. Clean D0 -> D3 -> D0 power cycle (no post-wake black-screen or clock cap) */
    CHECK(agx_wddm_set_power_state(&ctrl, false, 4000ULL, t0_ns + 60000000ULL));
    CHECK(!ctrl.in_d0 && !ctrl.vsync.enabled && !ctrl.source_visible);
    CHECK(gov.current_pstate == 0u && gov.current_freq_mhz == 0u);
    /* GetScanLine while in D3 returns vblank safely without fault */
    CHECK(agx_wddm_get_scanline(&ctrl, t0_ns + 70000000ULL, &in_vblank, &scanline));
    CHECK(in_vblank && scanline == 0u);

    CHECK(agx_wddm_set_power_state(&ctrl, true, 5000ULL, t0_ns + 80000000ULL));
    CHECK(ctrl.in_d0 && ctrl.vsync.enabled);
    CHECK(!ctrl.source_visible); /* WDDM spec: visibility resets off until DWM re-enables */
    CHECK(gov.d0_powered && gov.initdata_applied && gov.current_pstate == t6041->power.nominal_pstate);

    /* Workload after D0 resume boosts straight back to 100% turbo! */
    uint32_t ps = 0u;
    CHECK(agx_power_gov_on_workload(&gov, 4u, true, 5010ULL, &ps));
    CHECK(ps == t6041->power.max_pstate && gov.current_freq_mhz == 1578u);

    ++g_tests_passed;
}

/* ==========================================================================
 * 7. Display Brightness DDI, High-Res VSync KTIMER Pacing & Present NumMoves
 * ========================================================================== */
typedef struct mock_backlight {
    uint32_t calls;
    uint8_t  last_level;
    uint16_t last_pwm;
} mock_backlight_t;

static bool mock_set_backlight_pwm(void *ctx, uint8_t level_pct, uint16_t pwm_duty) {
    mock_backlight_t *bl = (mock_backlight_t *)ctx;
    bl->calls++;
    bl->last_level = level_pct;
    bl->last_pwm   = pwm_duty;
    return true;
}

static void test_brightness_vsync_timer_and_present_moves(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(t6041 != NULL);

    agx_wddm_adapter_ctrl_t ctrl;
    const uint64_t t0_ns = 2000000000ULL;
    CHECK(agx_wddm_ctrl_init(&ctrl, t6041, NULL, NULL, NULL,
                             3456u, 2234u, 120u, t0_ns));

    /* 7a. Display Brightness DDI (0-100%, AC/DC defaults, perceptual PWM) */
    uint8_t levels[128];
    uint8_t level_count = 0u;
    /* Buffer too small rejected cleanly */
    CHECK(!agx_wddm_get_possible_brightness(&ctrl, levels, 10u, &level_count));
    CHECK(level_count == 0u);
    CHECK(agx_wddm_get_possible_brightness(&ctrl, levels, sizeof(levels), &level_count));
    CHECK(level_count == AGX_BRIGHTNESS_LEVEL_COUNT);
    CHECK(levels[0] == AGX_BRIGHTNESS_DEFAULT_AC);
    CHECK(levels[1] == AGX_BRIGHTNESS_DEFAULT_DC);
    CHECK(levels[2] == 0u && levels[52] == 50u && levels[102] == 100u);

    uint8_t cur = 0u;
    CHECK(agx_wddm_get_brightness(&ctrl, &cur) && cur == AGX_BRIGHTNESS_DEFAULT_AC);

    mock_backlight_t bl;
    memset(&bl, 0, sizeof(bl));
    agx_dcp_backlight_ops_t bl_ops = { .ctx = &bl, .set_backlight_pwm = mock_set_backlight_pwm };

    /* 0% -> PWM 0, 1% -> non-zero visible floor, 50% -> perceptual gamma ~25%, 100% -> 0xFFFF */
    CHECK(agx_wddm_set_brightness(&ctrl, 0u, &bl_ops));
    CHECK(bl.last_level == 0u && bl.last_pwm == 0u);
    CHECK(agx_wddm_set_brightness(&ctrl, 1u, &bl_ops));
    CHECK(bl.last_level == 1u && bl.last_pwm >= 0x0100u);
    const uint16_t pwm_1 = bl.last_pwm;
    CHECK(agx_wddm_set_brightness(&ctrl, 50u, &bl_ops));
    CHECK(bl.last_level == 50u && bl.last_pwm > pwm_1 && bl.last_pwm < 0x8000u);
    /* Out-of-range >100% clamped safely to 100% */
    CHECK(agx_wddm_set_brightness(&ctrl, 200u, &bl_ops));
    CHECK(bl.last_level == 100u && bl.last_pwm == AGX_BRIGHTNESS_PWM_MAX);
    CHECK(agx_wddm_get_brightness(&ctrl, &cur) && cur == 100u);
    CHECK(bl.calls == 4u && ctrl.brightness.set_count == 4u);

    /* 7a-bis. WDDM Brightness v3 millinit <-> percent pure-integer perceptual curve */
    CHECK(agx_wddm_brightness_pct_to_millinits(0u) == AGX_BRIGHTNESS_MIN_MILLINITS);
    CHECK(agx_wddm_brightness_pct_to_millinits(100u) == AGX_BRIGHTNESS_MAX_MILLINITS);
    CHECK(agx_wddm_brightness_pct_to_millinits(255u) == AGX_BRIGHTNESS_MAX_MILLINITS);
    CHECK(agx_wddm_millinits_to_brightness_pct(0u) == 0u);
    CHECK(agx_wddm_millinits_to_brightness_pct(AGX_BRIGHTNESS_MIN_MILLINITS) == 0u);
    CHECK(agx_wddm_millinits_to_brightness_pct(AGX_BRIGHTNESS_MAX_MILLINITS) == 100u);
    CHECK(agx_wddm_millinits_to_brightness_pct(999999u) == 100u);
    CHECK(((AGX_BRIGHTNESS_MAX_MILLINITS - AGX_BRIGHTNESS_MIN_MILLINITS) %
           AGX_BRIGHTNESS_STEP_MILLINITS) == 0u);
    /* Optimal 300 nits maps sensibly (~77%) and every 0..100% level round-trips exactly */
    const uint8_t opt_pct = agx_wddm_millinits_to_brightness_pct(AGX_BRIGHTNESS_OPT_MILLINITS);
    CHECK(opt_pct >= 75u && opt_pct <= 80u);
    uint32_t prev_mn = 0u;
    for (uint32_t p = 0u; p <= 100u; ++p) {
        const uint32_t mn = agx_wddm_brightness_pct_to_millinits((uint8_t)p);
        CHECK(mn >= AGX_BRIGHTNESS_MIN_MILLINITS && mn <= AGX_BRIGHTNESS_MAX_MILLINITS);
        CHECK(p == 0u || mn > prev_mn);
        CHECK(agx_wddm_millinits_to_brightness_pct(mn) == (uint8_t)p);
        prev_mn = mn;
    }

    /* 7b. High-resolution VSync KTIMER/KDPC deadline pacing (120 Hz & 60 Hz) */
    const uint64_t due_120 = agx_wddm_compute_next_vsync_due_100ns(&ctrl, t0_ns);
    CHECK(due_120 >= 83332ULL && due_120 <= 83334ULL); /* 8.3333 ms */

    /* 3 ms after edge => ~5.3333 ms remaining (drift-compensated phase lock!) */
    const uint64_t due_120_mid = agx_wddm_compute_next_vsync_due_100ns(&ctrl, t0_ns + 3000000ULL);
    CHECK(due_120_mid >= 53330ULL && due_120_mid <= 53336ULL);

    /* Within 0.2 ms of edge => advances to next edge to avoid timer DPC spin */
    const uint64_t due_120_near = agx_wddm_compute_next_vsync_due_100ns(
        &ctrl, t0_ns + ctrl.vsync.period_ns - 200000ULL);
    CHECK(due_120_near >= 85000ULL && due_120_near <= 86000ULL);

    /* Switch to 60 Hz => 16.6667 ms (166,667 100-ns ticks) */
    CHECK(agx_wddm_set_refresh_hz(&ctrl, 60u, t0_ns));
    const uint64_t due_60 = agx_wddm_compute_next_vsync_due_100ns(&ctrl, t0_ns);
    CHECK(due_60 >= 166665ULL && due_60 <= 166668ULL);

    /* 7c. PresentDisplayOnly NumMoves + NumDirtyRects + deduplication & in-place scroll */
    const uint32_t W = 64u, H = 32u;
    uint32_t *src_bgra = (uint32_t *)calloc((size_t)W * H, sizeof(uint32_t));
    uint32_t *dst_10b  = (uint32_t *)calloc((size_t)W * H, sizeof(uint32_t));
    CHECK(src_bgra != NULL && dst_10b != NULL);

    for (uint32_t y = 0u; y < H; ++y) {
        for (uint32_t x = 0u; x < W; ++x) {
            src_bgra[y * W + x] = 0xFF000000u | ((x * 4u) << 16u) | ((y * 8u) << 8u) | 0x3Cu;
        }
    }

    dcp_surface_desc_t src_surf = {
        .base = src_bgra, .width = W, .height = H,
        .stride_bytes = W * 4u, .format = DCP_FMT_B8G8R8X8
    };
    dcp_surface_desc_t dst_surf = {
        .base = dst_10b, .width = W, .height = H,
        .stride_bytes = W * 4u, .format = DCP_FMT_X2R10G10B10
    };

    /* Move [0..32, 0..16] -> [16..48, 8..24], plus 1 redundant dirty inside move + 1 outside */
    dcp_move_rect_t moves[1] = {{
        .src_x = 0u, .src_y = 0u,
        .dst = { .left = 16u, .top = 8u, .right = 48u, .bottom = 24u }
    }};
    dcp_rect_t dirty[2] = {
        { .left = 20u, .top = 10u, .right = 40u, .bottom = 20u }, /* Covered by move! */
        { .left = 0u,  .top = 0u,  .right = 8u,  .bottom = 8u  }  /* Separate dirty rect */
    };
    dcp_blit_stats_t bstats;
    memset(&bstats, 0, sizeof(bstats));

    CHECK(dcp_blit_present_moves_and_dirty(&src_surf, &dst_surf, moves, 1u, dirty, 2u, &bstats));
    CHECK(bstats.moves_processed == 1u);
    CHECK(bstats.rects_deduplicated == 1u);
    /* Only 32*16 + 8*8 = 576 pixels blitted (NOT full 64*32 = 2048!) */
    CHECK(bstats.pixels_blitted == (32u * 16u + 8u * 8u));
    /* Pixel inside move dest converted accurately to X2R10G10B10 */
    CHECK(dst_10b[10u * W + 24u] == dcp_bgra8_to_x2r10g10b10_pixel(src_bgra[10u * W + 24u]));
    /* Pixel inside non-covered dirty rect converted accurately */
    CHECK(dst_10b[3u * W + 4u] == dcp_bgra8_to_x2r10g10b10_pixel(src_bgra[3u * W + 4u]));
    /* Untouched pixel outside both moves and dirty remains 0 (no full-screen overwrite) */
    CHECK(dst_10b[31u * W + 63u] == 0u);

    /* Overlap-safe in-place downward scroll (bottom-up copy) on src_surf */
    const uint32_t orig_row2_px5 = src_bgra[2u * W + 5u];
    const uint32_t orig_row4_px5 = src_bgra[4u * W + 5u];
    dcp_move_rect_t scroll_down = {
        .src_x = 0u, .src_y = 2u,
        .dst = { .left = 0u, .top = 6u, .right = 32u, .bottom = 14u }
    };
    dcp_blit_stats_t mstats;
    memset(&mstats, 0, sizeof(mstats));
    CHECK(dcp_move_rect_inplace(&src_surf, &scroll_down, &mstats));
    CHECK(mstats.moves_processed == 1u && mstats.pixels_blitted == 32u * 8u);
    CHECK(src_bgra[6u * W + 5u] == orig_row2_px5);
    CHECK(src_bgra[8u * W + 5u] == orig_row4_px5);

    /* Overlap-safe in-place rightward drag (right-to-left copy within row) */
    const uint32_t orig_row0_px1 = src_bgra[0u * W + 1u];
    const uint32_t orig_row0_px2 = src_bgra[0u * W + 2u];
    dcp_move_rect_t drag_right = {
        .src_x = 0u, .src_y = 0u,
        .dst = { .left = 4u, .top = 0u, .right = 20u, .bottom = 2u }
    };
    CHECK(dcp_move_rect_inplace(&src_surf, &drag_right, &mstats));
    CHECK(src_bgra[0u * W + 5u] == orig_row0_px1);
    CHECK(src_bgra[0u * W + 6u] == orig_row0_px2);

    free(src_bgra);
    free(dst_10b);
    ++g_tests_passed;
}

/* ==========================================================================
 * 8. AGX2 DWM Shader Micro-Compiler (Quad/Acrylic/Mica/NV12/Compute) &
 *    Freestanding D3D12 / DXGI UMD End-to-End Pipeline
 * ========================================================================== */
static void test_dwm_shaders_and_d3d12_umd_pipeline(void) {
    /* 8a. Separable Gaussian blur kernel normalization & bilinear tap pairing */
    agx_dwm_gaussian_kernel_t k9;
    CHECK(agx_dwm_compute_gaussian_kernel(2.2f, 4u, &k9));
    CHECK(k9.tap_count == 9u && k9.bilinear_samples == 3u); /* center + 2 pairs (5 total fetches) */
    float wsum = 0.0f;
    for (uint32_t i = 0u; i < k9.tap_count; ++i) {
        wsum += k9.weights[i];
    }
    CHECK(wsum > 0.999f && wsum < 1.001f);
    /* Symmetry check */
    CHECK(k9.weights[0] > 0.0f && (k9.weights[0] - k9.weights[8]) < 1e-5f &&
          (k9.weights[8] - k9.weights[0]) < 1e-5f);
    /* Bilinear half-kernel reconstruction: center + 2 * sum(pairs) == 1.0 */
    float bsum = k9.bilinear_weights[0];
    for (uint32_t i = 1u; i < k9.bilinear_samples; ++i) {
        bsum += 2.0f * k9.bilinear_weights[i];
        CHECK(k9.bilinear_offsets[i] > 0.0f);
    }
    CHECK(bsum > 0.999f && bsum < 1.001f);

    /* 8b. YUV -> RGB matrix verification (BT.709 limited studio range) */
    agx_dwm_yuv_constants_t yuv709;
    CHECK(agx_dwm_fill_yuv_constants(AGX_DWM_CS_BT709, true, 1920u, 1080u,
                                     DCP_FMT_X2R10G10B10, &yuv709));
    /* Studio white: Y=235/255, U=128/255, V=128/255 -> R=G=B ~= 1.0 */
    const float y_w = 235.0f / 255.0f;
    const float uv_n = 128.0f / 255.0f;
    const float r_w = yuv709.row_r[0] * y_w + yuv709.row_r[1] * uv_n + yuv709.row_r[2] * uv_n + yuv709.row_r[3];
    const float g_w = yuv709.row_g[0] * y_w + yuv709.row_g[1] * uv_n + yuv709.row_g[2] * uv_n + yuv709.row_g[3];
    const float b_w = yuv709.row_b[0] * y_w + yuv709.row_b[1] * uv_n + yuv709.row_b[2] * uv_n + yuv709.row_b[3];
    CHECK(r_w > 0.999f && r_w < 1.001f);
    CHECK(g_w > 0.999f && g_w < 1.001f);
    CHECK(b_w > 0.999f && b_w < 1.001f);
    /* Studio black: Y=16/255, U=128/255, V=128/255 -> R=G=B ~= 0.0 */
    const float y_b = 16.0f / 255.0f;
    const float r_b = yuv709.row_r[0] * y_b + yuv709.row_r[1] * uv_n + yuv709.row_r[2] * uv_n + yuv709.row_r[3];
    CHECK(r_b > -0.001f && r_b < 0.001f);

    /* 8c. Compile & validate all 7 DWM shader presets across M1 (G13G), M2 (G14G), M4 Max (G16X) */
    const agx_profile_id_t gen_ids[3] = {
        AGX_PROFILE_G13G_T8103, AGX_PROFILE_G14G_T8112, AGX_PROFILE_G16X_T6041
    };
    for (uint32_t gi = 0u; gi < 3u; ++gi) {
        const agx_hw_profile_t *prof = agx_hw_profile_by_id(gen_ids[gi]);
        CHECK(prof != NULL);
        agx_dwm_shader_library_t *lib =
            (agx_dwm_shader_library_t *)calloc(1u, sizeof(agx_dwm_shader_library_t));
        CHECK(lib != NULL);
        CHECK(agx_dwm_shader_library_init(lib, prof, DCP_FMT_X2R10G10B10) == AGX_SABI_OK);
        CHECK(lib->compiled_count == AGX_DWM_PRESET_COUNT);
        for (uint32_t pi = 0u; pi < (uint32_t)AGX_DWM_PRESET_COUNT; ++pi) {
            const agx_dwm_compiled_pipeline_t *p =
                agx_dwm_shader_library_get(lib, (agx_dwm_preset_id_t)pi);
            CHECK(p != NULL && p->compiled);
            if (p->is_compute) {
                CHECK(p->cs.valid && p->cs.header.usc_code_size >= 16u);
            } else {
                CHECK(p->vs.valid && p->ps.valid);
            }
        }
        /* Distinct PSO keys between Textured Quad and NV12 */
        CHECK(!agx_pso_cache_key_equal(
            &lib->presets[AGX_DWM_PRESET_TEXTURED_QUAD].pso_key,
            &lib->presets[AGX_DWM_PRESET_NV12_TO_RGB].pso_key));
        free(lib);
    }

    /* 8d. Full End-to-End D3D12 UMD + UAT + Firmware Queue + DirectFlip SwapChain on M4 Max */
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(t6041 != NULL);

    agx_umd_adapter_t adapter;
    CHECK(agx_umd_adapter_init(&adapter, t6041) == AGX_UMD_OK);
    CHECK(adapter.wddm_major == 3u && adapter.wddm_minor == 2u);
    CHECK(adapter.d3d12_feature_level == AGX_D3D_FEATURE_LEVEL_12_1);
    CHECK(adapter.uma && adapter.cache_coherent_uma && adapter.supports_2mb_large_pages);
    CHECK(adapter.max_refresh_hz == 120u);

    agx_vmid_policy_t vmid_pol = agx_vmid_policy_default(0x10000000000ULL);
    agx_uat_context_mgr_t *ctx_mgr =
        (agx_uat_context_mgr_t *)calloc(1u, sizeof(agx_uat_context_mgr_t));
    agx_uat_leaf_table_t *uat_leaf =
        (agx_uat_leaf_table_t *)calloc(1u, sizeof(agx_uat_leaf_table_t));
    agx_fw_queue_mgr_t *fw_mgr =
        (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
    agx_umd_device_t *dev =
        (agx_umd_device_t *)calloc(1u, sizeof(agx_umd_device_t));
    CHECK(ctx_mgr != NULL && uat_leaf != NULL && fw_mgr != NULL && dev != NULL);

    CHECK(agx_uat_ctx_mgr_init(ctx_mgr, t6041, &vmid_pol) == AGX_UAT_OK);

    mock_asc_mmio_t asc_hw;
    memset(&asc_hw, 0, sizeof(asc_hw));
    agx_asc_mmio_ops_t mmio_ops = {
        .ctx             = &asc_hw,
        .read32          = mock_asc_read32,
        .write64         = mock_asc_write64,
        .memory_barrier  = mock_asc_barrier,
        .quiesce_pipes   = mock_asc_quiesce,
        .resume_firmware = mock_asc_resume
    };
    CHECK(agx_fw_queue_mgr_init(fw_mgr, t6041, &mmio_ops) == AGX_FW_OK);

    uint64_t ring_ta[64], ring_3d[64], ring_cs[64], ring_bl[64];
    uint8_t  ring_ctrl[64 * AGX_FW_CTRL_MSG_SIZE];
    memset(ring_ta, 0, sizeof(ring_ta));
    memset(ring_3d, 0, sizeof(ring_3d));
    memset(ring_cs, 0, sizeof(ring_cs));
    memset(ring_bl, 0, sizeof(ring_bl));
    memset(ring_ctrl, 0, sizeof(ring_ctrl));

    CHECK(agx_fw_channel_bind(fw_mgr, AGX_FW_CHAN_TA, 0x100000000ULL, 0x100010000ULL,
                              ring_ta, NULL, 64u, 0u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(fw_mgr, AGX_FW_CHAN_3D, 0x100020000ULL, 0x100030000ULL,
                              ring_3d, NULL, 64u, 1u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(fw_mgr, AGX_FW_CHAN_COMPUTE, 0x100040000ULL, 0x100050000ULL,
                              ring_cs, NULL, 64u, 2u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(fw_mgr, AGX_FW_CHAN_FWCTRL, 0x100060000ULL, 0x100070000ULL,
                              NULL, ring_ctrl, 64u, 3u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(fw_mgr, AGX_FW_CHAN_BLIT, 0x100080000ULL, 0x100090000ULL,
                              ring_bl, NULL, 64u, 4u, NULL, NULL, NULL) == AGX_FW_OK);

    agx_power_governor_t gov;
    CHECK(agx_power_gov_init(&gov, t6041, AGX_PWR_MODE_BALANCED));
    CHECK(agx_power_gov_apply_initdata(&gov, NULL));

    CHECK(agx_umd_device_create(dev, &adapter, ctx_mgr, uat_leaf, fw_mgr,
                                &gov, NULL, 4242ULL, DCP_FMT_X2R10G10B10) == AGX_UMD_OK);
    CHECK(dev->uat_context_id >= AGX_UAT_USER_CONTEXT_MIN &&
          dev->uat_context_id <= AGX_UAT_USER_CONTEXT_MAX);
    CHECK(ctx_mgr->active_user_contexts == 1u);

    /* Create 2 MiB-aligned intermediate Acrylic RT & 64 KiB-aligned window texture */
    agx_umd_resource_desc_t blur_rt_desc = {
        .kind = AGX_UMD_RES_TEX2D, .heap_type = AGX_UMD_HEAP_DEFAULT,
        .dxgi_format = AGX_DXGI_FMT_R10G10B10A2_UNORM, .dcp_format = DCP_FMT_X2R10G10B10,
        .width = 1024u, .height = 512u, .mip_levels = 1u,
        .stride_bytes = 1024u * 4u, .size_bytes = 0x200000ULL, /* Exact 2 MiB */
        .allow_render_target = true, .allow_uav = true
    };
    agx_umd_resource_t blur_rt, win_tex;
    CHECK(agx_umd_resource_create(dev, &blur_rt_desc, 0x10800000000ULL, NULL, &blur_rt) == AGX_UMD_OK);
    CHECK(blur_rt.mapped && blur_rt.uat_2mb_blocks == 1u);
    uint64_t resolved_pa = 0ULL, resolved_pte = 0ULL;
    CHECK(agx_uat_leaf_resolve_va(uat_leaf, blur_rt.gpu_va + 0x12345ULL, &resolved_pa, &resolved_pte));
    CHECK(resolved_pa == 0x10800000000ULL + 0x12345ULL);
    CHECK((resolved_pte & AGX_UAT_PTE_CONTIGUOUS) != 0ULL);

    agx_umd_resource_desc_t win_desc = {
        .kind = AGX_UMD_RES_TEX2D, .heap_type = AGX_UMD_HEAP_DEFAULT,
        .dxgi_format = AGX_DXGI_FMT_B8G8R8A8_UNORM, .dcp_format = DCP_FMT_B8G8R8X8,
        .width = 256u, .height = 256u, .mip_levels = 4u,
        .stride_bytes = 256u * 4u, .size_bytes = 256ULL * 256ULL * 4ULL, /* 256 KiB = 4x64KiB */
        .allow_render_target = false, .allow_uav = false
    };
    CHECK(agx_umd_resource_create(dev, &win_desc, 0x10801000000ULL, NULL, &win_tex) == AGX_UMD_OK);
    CHECK(win_tex.mapped && win_tex.uat_64k_batches >= 1u);

    /* Create PSOs & verify 128-bit PSO cache hit on duplicate creation */
    agx_umd_pso_t pso_quad, pso_quad_dup, pso_blur_h, pso_blur_v, pso_nv12, pso_cs_blit;
    CHECK(agx_umd_pso_create_dwm_preset(dev, AGX_DWM_PRESET_TEXTURED_QUAD, NULL, &pso_quad) == AGX_UMD_OK);
    CHECK(!pso_quad.cache_hit);
    CHECK(agx_umd_pso_create_dwm_preset(dev, AGX_DWM_PRESET_TEXTURED_QUAD, NULL, &pso_quad_dup) == AGX_UMD_OK);
    CHECK(pso_quad_dup.cache_hit && dev->stats.pso_cache_hits == 1u);

    CHECK(agx_umd_pso_create_dwm_preset(dev, AGX_DWM_PRESET_ACRYLIC_BLUR_H, NULL, &pso_blur_h) == AGX_UMD_OK);
    agx_dwm_compile_options_t mica_opt = agx_dwm_default_options(DCP_FMT_X2R10G10B10);
    mica_opt.backdrop_style = AGX_DWM_BACKDROP_MICA;
    CHECK(agx_umd_pso_create_dwm_preset(dev, AGX_DWM_PRESET_ACRYLIC_BLUR_V, &mica_opt, &pso_blur_v) == AGX_UMD_OK);
    CHECK(agx_umd_pso_create_dwm_preset(dev, AGX_DWM_PRESET_NV12_TO_RGB, NULL, &pso_nv12) == AGX_UMD_OK);
    CHECK(agx_umd_pso_create_dwm_preset(dev, AGX_DWM_PRESET_COMPUTE_TILE_BLIT, NULL, &pso_cs_blit) == AGX_UMD_OK);

    /* Create triple-buffered DXGI SwapChain (1920x1080 10-bit X2R10G10B10 @ 120 Hz ProMotion) */
    mock_dcp_scanout_t dcp_hw;
    memset(&dcp_hw, 0, sizeof(dcp_hw));
    agx_dcp_scanout_ops_t dcp_ops = {
        .ctx = &dcp_hw, .commit_flip = mock_dcp_commit_flip, .set_vrr_period = mock_dcp_set_vrr
    };
    agx_df_panel_config_t panel_cfg;
    memset(&panel_cfg, 0, sizeof(panel_cfg));
    panel_cfg.width              = 1920u;
    panel_cfg.height             = 1080u;
    panel_cfg.stride_bytes       = 1920u * 4u;
    panel_cfg.native_format      = DCP_FMT_X2R10G10B10;
    panel_cfg.min_refresh_hz     = 24u;
    panel_cfg.max_refresh_hz     = 120u;
    panel_cfg.initial_refresh_hz = 120u;
    panel_cfg.vrr_enabled        = true;
    panel_cfg.tearing_supported  = true;
    panel_cfg.directflip_enabled = true;

    const uint64_t bb_pas[3] = {
        0x10900000000ULL, 0x10901000000ULL, 0x10902000000ULL
    };
    agx_umd_swapchain_t *sc =
        (agx_umd_swapchain_t *)calloc(1u, sizeof(agx_umd_swapchain_t));
    CHECK(sc != NULL);
    CHECK(agx_umd_swapchain_create(sc, dev, &panel_cfg, &dcp_ops, 3u, bb_pas, NULL) == AGX_UMD_OK);

    agx_umd_resource_t *backbuf = NULL;
    uint32_t bb_idx = 99u;
    CHECK(agx_umd_swapchain_acquire_backbuffer(sc, &backbuf, &bb_idx) == AGX_UMD_OK);
    CHECK(backbuf != NULL && bb_idx == 0u && backbuf->uat_2mb_blocks >= 3u);

    /* Record full DWM desktop frame: Quad + 2-pass Acrylic/Mica Blur + NV12 Video + Compute + Copy */
    agx_umd_cmd_list_t *cl =
        (agx_umd_cmd_list_t *)calloc(1u, sizeof(agx_umd_cmd_list_t));
    CHECK(cl != NULL);
    CHECK(agx_umd_cmd_list_init(cl, AGX_UMD_CMD_LIST_DIRECT) == AGX_UMD_OK);

    agx_dwm_quad_constants_t quad_c = {
        .rect_ndc = { 1.0f, 1.0f, 0.0f, 0.0f },
        .uv_rect  = { 0.0f, 0.0f, 1.0f, 1.0f },
        .tint_opacity = { 1.0f, 1.0f, 1.0f, 0.95f }
    };
    CHECK(agx_umd_cmd_dwm_composite_quad(cl, &pso_quad, backbuf, &quad_c, true) == AGX_UMD_OK);

    agx_dwm_acrylic_constants_t blur_h_c = {
        .texel_dir = { 1.0f / 1920.0f, 0.0f, 4.0f, 0.0f },
        .tint_color = { 0.12f, 0.14f, 0.18f, 0.72f },
        .luminosity = { 0.85f, 0.0f, 0.0f, 0.0f }
    };
    agx_dwm_acrylic_constants_t blur_v_c = {
        .texel_dir = { 0.0f, 1.0f / 1080.0f, 4.0f, 0.02f },
        .tint_color = { 0.12f, 0.14f, 0.18f, 0.72f },
        .luminosity = { 0.85f, 0.0f, 1.0f, 0.0f }
    };
    CHECK(agx_umd_cmd_dwm_acrylic_blur(cl, &pso_blur_h, &pso_blur_v,
                                       &blur_rt, backbuf, &blur_h_c, &blur_v_c) == AGX_UMD_OK);
    CHECK(agx_umd_cmd_dwm_video_convert(cl, &pso_nv12, backbuf, &yuv709) == AGX_UMD_OK);

    /* Compute tile-blit dispatch + async copy texture region */
    uint32_t cs_consts[8] = { 1920u, 1080u, 32u, 32u, 0u, 0u, 1u, 0u };
    CHECK(agx_umd_cmd_set_pso(cl, &pso_cs_blit) == AGX_UMD_OK);
    CHECK(agx_umd_cmd_set_root_constants(cl, 0u, cs_consts, 8u) == AGX_UMD_OK);
    CHECK(agx_umd_cmd_dispatch(cl, 240u, 135u, 1u) == AGX_UMD_OK);
    CHECK(agx_umd_cmd_resource_barrier(cl, &blur_rt, AGX_UMD_STATE_COPY_DEST) == AGX_UMD_OK);
    CHECK(agx_umd_cmd_copy_texture_region(cl, &win_tex, &blur_rt, NULL) == AGX_UMD_OK);
    CHECK(agx_umd_cmd_close(cl) == AGX_UMD_OK);

    /* Execute command list -> verify TA+3D+Compute+Blit packets, coalesced doorbells, TVB, P-max boost */
    const agx_umd_cmd_list_t *list_arr[1] = { cl };
    agx_umd_exec_result_t exec_res;
    CHECK(agx_umd_execute_command_lists(dev, list_arr, 1u, 6000ULL, &exec_res) == AGX_UMD_OK);
    /* 4 render passes (Quad + Blur H + Blur V + NV12) => 4 TA + 4 3D + 1 Compute + 1 Blit = 10 packets! */
    CHECK(exec_res.ta_packets == 4u && exec_res.frag3d_packets == 4u);
    CHECK(exec_res.compute_packets == 1u && exec_res.blit_packets == 1u);
    CHECK(exec_res.packets_submitted == 10u);
    /* Coalesced doorbells: max 4 (1 per dirty work channel) for 10 packets! */
    CHECK(exec_res.doorbells_rung == 4u);
    CHECK(exec_res.tvb_blocks_reserved > 0u);
    CHECK(exec_res.usc_uniform_words_emitted >= 5u);
    /* P-max boost governor unlocked straight to M4 Max 1578 MHz turbo! */
    CHECK(exec_res.applied_pstate == t6041->power.max_pstate);
    CHECK(gov.current_freq_mhz == 1578u);

    /* Simulate GPU completion of all 4 work channels & present via DirectFlip */
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_TA,
                                    fw_mgr->channels[AGX_FW_CHAN_TA].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_TA].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_3D,
                                    fw_mgr->channels[AGX_FW_CHAN_3D].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_3D].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_COMPUTE,
                                    fw_mgr->channels[AGX_FW_CHAN_COMPUTE].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_COMPUTE].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_BLIT,
                                    fw_mgr->channels[AGX_FW_CHAN_BLIT].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_BLIT].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_poll_completions(fw_mgr, NULL, 0u) == 10u);
    CHECK(fw_mgr->completed_wddm_fence == exec_res.last_signaled_fence);

    agx_df_present_result_t pres;
    CHECK(agx_umd_swapchain_present(sc, 1u, false, exec_res.last_signaled_fence,
                                    1000000000ULL, &pres) == AGX_UMD_OK);
    CHECK(pres.path_taken == AGX_DF_PATH_INDEPENDENT_FLIP &&
          pres.fallback_reason == AGX_DF_FALLBACK_NONE &&
          pres.committed_immediately);
    uint64_t latched_id = 0ULL;
    CHECK(agx_umd_swapchain_on_vsync(sc, 1008333333ULL, &latched_id) == AGX_UMD_OK);
    CHECK(latched_id == pres.present_id && dcp_hw.flip_commits == 1u);

    /* Clean device teardown releases UAT ASID */
    agx_umd_device_destroy(dev);
    CHECK(ctx_mgr->active_user_contexts == 0u);

    free(cl);
    free(sc);
    free(dev);
    free(fw_mgr);
    free(uat_leaf);
    free(ctx_mgr);
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 9: Asahi-DRM Kernel Bridge (Full Honeykrisp Round-Trip + Error Bounds)
 *         & External USB-C DisplayPort Alt-Mode Target #1 Hotplug
 * ========================================================================== */

typedef struct drm_escape_pkt {
    asi_agx_escape_hdr_t hdr;
    union {
        asi_agx_params_global_t params;
        asi_agx_vm_create_t     vm_create;
        asi_agx_vm_destroy_t    vm_destroy;
        asi_agx_bo_create_t     bo_create;
        asi_agx_bo_destroy_t    bo_destroy;
        asi_agx_bo_get_info_t   bo_info;
        asi_agx_vm_bind_t       vm_bind;
        asi_agx_queue_create_t  queue_create;
        asi_agx_queue_destroy_t queue_destroy;
        asi_agx_submit_t        submit;
        asi_agx_syncobj_wait_t  sync_wait;
    } u;
} drm_escape_pkt_t;

static asi_agx_status_t drm_send(agx_drm_bridge_t *bridge,
                                 drm_escape_pkt_t *pkt,
                                 asi_agx_op_t op,
                                 uint32_t payload_size,
                                 uint64_t now_ms) {
    pkt->hdr.magic        = ASI_AGX_ESC_MAGIC;
    pkt->hdr.version      = ASI_AGX_UAPI_VERSION;
    pkt->hdr.op           = (uint32_t)op;
    pkt->hdr.flags        = 0u;
    pkt->hdr.payload_size = payload_size;
    pkt->hdr.status       = 0;
    pkt->hdr.reserved     = 0ULL;
    return agx_drm_bridge_dispatch(bridge,
                                   pkt,
                                   (uint32_t)sizeof(asi_agx_escape_hdr_t) + payload_size,
                                   now_ms);
}

static void test_asahi_drm_bridge_and_ext_dp_target(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    const agx_hw_profile_t *g14g  = agx_hw_profile_by_id(AGX_PROFILE_G14G_T8112);
    CHECK(t6041 != NULL && g14g != NULL);

    agx_uat_context_mgr_t *ctx_mgr =
        (agx_uat_context_mgr_t *)calloc(1u, sizeof(agx_uat_context_mgr_t));
    agx_uat_leaf_table_t *leaf_pool =
        (agx_uat_leaf_table_t *)calloc(AGX_DRM_DEFAULT_LEAF_POOL,
                                       sizeof(agx_uat_leaf_table_t));
    agx_fw_queue_mgr_t *fw_mgr =
        (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
    agx_drm_bridge_t *bridge =
        (agx_drm_bridge_t *)calloc(1u, sizeof(agx_drm_bridge_t));
    drm_escape_pkt_t *pkt =
        (drm_escape_pkt_t *)calloc(1u, sizeof(drm_escape_pkt_t));
    CHECK(ctx_mgr != NULL && leaf_pool != NULL && fw_mgr != NULL &&
          bridge != NULL && pkt != NULL);

    agx_vmid_policy_t vmid = agx_vmid_policy_default(0x10000000000ULL);
    CHECK(agx_uat_ctx_mgr_init(ctx_mgr, t6041, &vmid) == AGX_UAT_OK);

    mock_asc_mmio_t mock;
    memset(&mock, 0, sizeof(mock));
    agx_asc_mmio_ops_t mmio_ops = {
        .ctx             = &mock,
        .read32          = mock_asc_read32,
        .write64         = mock_asc_write64,
        .memory_barrier  = mock_asc_barrier,
        .quiesce_pipes   = mock_asc_quiesce,
        .resume_firmware = mock_asc_resume
    };
    CHECK(agx_fw_queue_mgr_init(fw_mgr, t6041, &mmio_ops) == AGX_FW_OK);

    agx_power_governor_t gov;
    CHECK(agx_power_gov_init(&gov, t6041, AGX_PWR_MODE_BALANCED));
    CHECK(agx_power_gov_apply_initdata(&gov, NULL));

    CHECK(agx_drm_bridge_init(bridge, t6041, ctx_mgr, fw_mgr, &gov,
                              leaf_pool, AGX_DRM_DEFAULT_LEAF_POOL, NULL));

    /* 1. GET_PARAMS: verify Mesa Honeykrisp drm_asahi_params_global parity */
    memset(pkt, 0, sizeof(*pkt));
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_GET_PARAMS,
                   (uint32_t)sizeof(asi_agx_params_global_t), 100ULL) == ASI_AGX_OK);
    CHECK(pkt->hdr.status == ASI_AGX_OK);
    CHECK(pkt->u.params.chip_id == 0x6041u);
    CHECK(pkt->u.params.gpu_generation == 16u);
    CHECK(pkt->u.params.gpu_variant == (uint32_t)'X');
    CHECK(pkt->u.params.gpu_revision == 0x00u);
    CHECK(pkt->u.params.num_clusters_total == t6041->num_clusters);
    CHECK(pkt->u.params.num_cores_per_cluster == t6041->cores_per_cluster);
    CHECK(pkt->u.params.vm_page_size == 16384u);
    CHECK(pkt->u.params.vm_user_start == AGX_DRM_USER_VA_START);
    CHECK(pkt->u.params.vm_user_end == (1ULL << t6041->uat_va_bits));
    CHECK(pkt->u.params.max_frequency_khz == t6041->power.turbo_freq_mhz * 1000u);
    CHECK(pkt->u.params.timestamp_frequency_hz == ASI_AGX_TIMESTAMP_FREQ_HZ);
    CHECK((pkt->u.params.features & ASI_AGX_FEAT_SOFT_FAULTS) != 0ULL);
    CHECK((pkt->u.params.features & ASI_AGX_FEAT_SUPPORTS_64KB_PAGES) != 0ULL);
    CHECK((pkt->u.params.features & ASI_AGX_FEAT_SUPPORTS_LARGE_UAT) != 0ULL);
    CHECK((pkt->u.params.features & ASI_AGX_FEAT_COHERENT_UNIFIED_MEM) != 0ULL);
    CHECK(pkt->u.params.core_masks[0] == ((1ULL << t6041->cores_per_cluster) - 1ULL));

    /* 2. VM_CREATE: allocate two isolated VMs with distinct UAT ASIDs */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_create.owner_pid = 1337ULL;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_CREATE,
                   (uint32_t)sizeof(asi_agx_vm_create_t), 101ULL) == ASI_AGX_OK);
    const uint32_t vm1_id   = pkt->u.vm_create.vm_id;
    const uint32_t vm1_asid = pkt->u.vm_create.uat_asid;
    const uint64_t vm1_kstart = pkt->u.vm_create.kernel_start;
    CHECK(vm1_id == 1u && vm1_asid >= AGX_UAT_USER_CONTEXT_MIN &&
          vm1_asid <= AGX_UAT_USER_CONTEXT_MAX);
    CHECK(vm1_kstart == (1ULL << t6041->uat_va_bits) - AGX_DRM_KERNEL_VA_MIN_SIZE);

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_create.owner_pid = 2000ULL;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_CREATE,
                   (uint32_t)sizeof(asi_agx_vm_create_t), 102ULL) == ASI_AGX_OK);
    const uint32_t vm2_id   = pkt->u.vm_create.vm_id;
    const uint32_t vm2_asid = pkt->u.vm_create.uat_asid;
    CHECK(vm2_id == 2u && vm2_asid != vm1_asid);

    /* 3. BO_CREATE (2 MiB, 64 KiB, 16 KiB private) & BO_GET_INFO */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_create.size  = 0x200000ULL; /* 2 MiB -> 2 MiB contiguous granule */
    pkt->u.bo_create.flags = ASI_AGX_BO_FLAG_WRITEBACK | ASI_AGX_BO_FLAG_COHERENT;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_CREATE,
                   (uint32_t)sizeof(asi_agx_bo_create_t), 103ULL) == ASI_AGX_OK);
    const uint32_t bo_2mb    = pkt->u.bo_create.bo_handle;
    const uint64_t bo_2mb_pa = pkt->u.bo_create.phys_addr;
    CHECK(bo_2mb > 0u && pkt->u.bo_create.page_size == AGX_UAT_CONTIG_2MB_SIZE);
    CHECK((bo_2mb_pa & (AGX_UAT_CONTIG_2MB_SIZE - 1ULL)) == 0ULL);

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_create.size  = 0x10000ULL; /* 64 KiB -> 64 KiB fast-path granule */
    pkt->u.bo_create.flags = ASI_AGX_BO_FLAG_COHERENT;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_CREATE,
                   (uint32_t)sizeof(asi_agx_bo_create_t), 104ULL) == ASI_AGX_OK);
    const uint32_t bo_64k    = pkt->u.bo_create.bo_handle;
    const uint64_t bo_64k_pa = pkt->u.bo_create.phys_addr;
    CHECK(bo_64k > 0u && pkt->u.bo_create.page_size == AGX_WDDM_64KB_SIZE);

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_create.size  = 12345ULL; /* Rounds up to 16 KiB */
    pkt->u.bo_create.flags = ASI_AGX_BO_FLAG_VM_PRIVATE;
    pkt->u.bo_create.vm_id = vm1_id;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_CREATE,
                   (uint32_t)sizeof(asi_agx_bo_create_t), 105ULL) == ASI_AGX_OK);
    const uint32_t bo_priv    = pkt->u.bo_create.bo_handle;
    const uint64_t bo_priv_pa = pkt->u.bo_create.phys_addr;
    CHECK(pkt->u.bo_create.size == 16384ULL && pkt->u.bo_create.page_size == 16384u);

    /* BO_GET_INFO verification */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_info.bo_handle = bo_priv;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_GET_INFO,
                   (uint32_t)sizeof(asi_agx_bo_get_info_t), 106ULL) == ASI_AGX_OK);
    CHECK(pkt->u.bo_info.size == 16384ULL && pkt->u.bo_info.phys_addr == bo_priv_pa);
    CHECK(pkt->u.bo_info.vm_id == vm1_id && pkt->u.bo_info.bind_count == 0u);
    CHECK(pkt->u.bo_info.mmap_offset != 0ULL);

    /* 4. VM_BIND: batch 2 MiB + 64 KiB + 16 KiB + SINGLE_PAGE with 1 coalesced TLBI */
    const uint64_t va_2mb    = 0x200000000ULL;
    const uint64_t va_64k    = 0x200200000ULL;
    const uint64_t va_priv   = 0x200210000ULL;
    const uint64_t va_sparse = 0x200220000ULL;

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm1_id;
    pkt->u.vm_bind.num_binds = 4u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ | ASI_AGX_BIND_WRITE,
        .bo_handle = bo_2mb, .bo_offset = 0ULL, .range = 0x200000ULL, .gpu_va = va_2mb
    };
    pkt->u.vm_bind.ops[1] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ | ASI_AGX_BIND_WRITE,
        .bo_handle = bo_64k, .bo_offset = 0ULL, .range = 0x10000ULL, .gpu_va = va_64k
    };
    pkt->u.vm_bind.ops[2] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ,
        .bo_handle = bo_priv, .bo_offset = 0ULL, .range = 0x4000ULL, .gpu_va = va_priv
    };
    pkt->u.vm_bind.ops[3] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ | ASI_AGX_BIND_SINGLE_PAGE,
        .bo_handle = bo_priv, .bo_offset = 0ULL, .range = 0x10000ULL, .gpu_va = va_sparse
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 110ULL) == ASI_AGX_OK);
    CHECK(pkt->u.vm_bind.contig_2mb_blocks == 1u);
    CHECK(pkt->u.vm_bind.fastpath_64k_batches == 1u);
    CHECK(pkt->u.vm_bind.tlbi_flushes_issued == 1u); /* Coalesced 4 bind ops -> 1 TLBI! */
    CHECK(pkt->u.vm_bind.uat_entries_written == 128u + 4u + 1u + 4u);

    /* Verify live UAT page table resolution (2 MiB contiguous PTE, 64 KiB, SINGLE_PAGE) */
    uint64_t r_pa = 0ULL, r_pte = 0ULL;
    CHECK(agx_drm_bridge_resolve_va(bridge, vm1_id, va_2mb + 0x12345ULL, &r_pa, &r_pte));
    CHECK(r_pa == bo_2mb_pa + 0x12345ULL);
    CHECK((r_pte & AGX_UAT_PTE_CONTIGUOUS) != 0ULL);
    CHECK(agx_drm_bridge_resolve_va(bridge, vm1_id, va_64k + 0x8123ULL, &r_pa, &r_pte));
    CHECK(r_pa == bo_64k_pa + 0x8123ULL);
    /* Single-page sparse bind repeats page 0 across all 4x 16 KiB pages */
    CHECK(agx_drm_bridge_resolve_va(bridge, vm1_id, va_sparse + 0xC100ULL, &r_pa, &r_pte));
    CHECK(r_pa == bo_priv_pa + 0x100ULL);

    /* 5. QUEUE_CREATE (full TA/3D/Compute/Blit queue on vm1) */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.queue_create.flags         = ASI_AGX_QUEUE_CAP_ALL;
    pkt->u.queue_create.vm_id         = vm1_id;
    pkt->u.queue_create.priority      = ASI_AGX_PRIORITY_HIGH;
    pkt->u.queue_create.usc_exec_base = va_2mb;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_QUEUE_CREATE,
                   (uint32_t)sizeof(asi_agx_queue_create_t), 115ULL) == ASI_AGX_OK);
    const uint32_t q1_id = pkt->u.queue_create.queue_id;
    CHECK(q1_id == 1u);

    /* 6. SUBMIT: batched Render(TA+3D) + Compute + Blit with barriers, TVB & P-max boost */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.submit.queue_id       = q1_id;
    pkt->u.submit.cmd_count      = 3u;
    pkt->u.submit.out_sync_count = 1u;
    pkt->u.submit.submit_tick_ms = 200ULL;
    pkt->u.submit.out_syncs[0]   = (asi_agx_sync_item_t){
        .sync_type = ASI_AGX_SYNC_TIMELINE_SYNCOBJ, .handle = 0u, .timeline_value = 42ULL
    };
    pkt->u.submit.cmds[0] = (asi_agx_submit_cmd_t){
        .cmd_kind = ASI_AGX_CMD_RENDER_TA_3D,
        .flags = ASI_AGX_RENDER_PROCESS_EMPTY_TILES,
        .vdm_or_cdm_gpu_va = va_2mb,
        .frag_cmd_gpu_va = va_2mb + 0x1000ULL,
        .cmd_bytes = 0x400u,
        .frag_cmd_bytes = 0x400u,
        .width_px = 3840u,
        .height_px = 2160u,
        .estimated_primitives = 65536u,
        .vdm_barrier = ASI_AGX_BARRIER_NONE,
        .cdm_barrier = ASI_AGX_BARRIER_NONE
    };
    pkt->u.submit.cmds[1] = (asi_agx_submit_cmd_t){
        .cmd_kind = ASI_AGX_CMD_COMPUTE,
        .vdm_or_cdm_gpu_va = va_64k,
        .cmd_bytes = 0x200u,
        .vdm_barrier = 1u, /* Wait on Render #1 */
        .cdm_barrier = ASI_AGX_BARRIER_NONE
    };
    pkt->u.submit.cmds[2] = (asi_agx_submit_cmd_t){
        .cmd_kind = ASI_AGX_CMD_BLIT,
        .vdm_or_cdm_gpu_va = va_64k + 0x1000ULL,
        .cmd_bytes = 0x100u,
        .vdm_barrier = ASI_AGX_BARRIER_NONE,
        .cdm_barrier = 1u /* Wait on Compute #1 */
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 200ULL) == ASI_AGX_OK);
    /* 1 TA + 1 3D + 1 Compute + 1 Blit = 4 packets across 4 channels */
    CHECK(pkt->u.submit.packets_submitted == 4u);
    CHECK(pkt->u.submit.doorbells_rung == 4u);
    CHECK(pkt->u.submit.tvb_blocks_reserved > 0u);
    CHECK(pkt->u.submit.applied_pstate == t6041->power.max_pstate);
    CHECK(pkt->u.submit.applied_freq_mhz == t6041->power.turbo_freq_mhz);
    const uint64_t sub_fence = pkt->u.submit.out_fence;
    const uint32_t sub_sync  = pkt->u.submit.syncobj_handle;
    CHECK(sub_fence == 4ULL && sub_sync > 0u);
    CHECK(pkt->u.submit.out_syncs[0].handle == sub_sync);

    /* 7. SYNCOBJ_WAIT: returns TIMEOUT before GPU signals, then OK after HW completion */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.sync_wait.count      = 1u;
    pkt->u.sync_wait.flags      = ASI_AGX_WAIT_FLAG_ALL | ASI_AGX_WAIT_FLAG_POLL_ONLY;
    pkt->u.sync_wait.handles[0] = sub_sync;
    pkt->u.sync_wait.points[0]  = 42ULL;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SYNCOBJ_WAIT,
                   (uint32_t)sizeof(asi_agx_syncobj_wait_t), 205ULL) == ASI_AGX_ERR_TIMEOUT);
    CHECK(pkt->u.sync_wait.signaled_mask == 0u && pkt->u.sync_wait.completed_fence == 0ULL);

    /* Simulate GPU completing all 4 work pipes */
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_TA,
                                    fw_mgr->channels[AGX_FW_CHAN_TA].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_TA].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_3D,
                                    fw_mgr->channels[AGX_FW_CHAN_3D].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_3D].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_COMPUTE,
                                    fw_mgr->channels[AGX_FW_CHAN_COMPUTE].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_COMPUTE].cpu_wptr) == AGX_FW_OK);
    CHECK(agx_fw_notify_hw_progress(fw_mgr, AGX_FW_CHAN_BLIT,
                                    fw_mgr->channels[AGX_FW_CHAN_BLIT].last_allocated_stamp,
                                    fw_mgr->channels[AGX_FW_CHAN_BLIT].cpu_wptr) == AGX_FW_OK);

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.sync_wait.count      = 1u;
    pkt->u.sync_wait.flags      = ASI_AGX_WAIT_FLAG_ALL;
    pkt->u.sync_wait.timeout_ns = 1000000ULL;
    pkt->u.sync_wait.handles[0] = sub_sync;
    pkt->u.sync_wait.points[0]  = 42ULL;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SYNCOBJ_WAIT,
                   (uint32_t)sizeof(asi_agx_syncobj_wait_t), 210ULL) == ASI_AGX_OK);
    CHECK(pkt->u.sync_wait.signaled_mask == 1u);
    CHECK(pkt->u.sync_wait.completed_fence == sub_fence);
    CHECK(bridge->reserved_tvb_outstanding == 0u); /* TVB blocks released cleanly */

    /* 8. Error & bounds validation suite */
    /* 8a. Bad magic, bad version, non-zero reserved, truncated buffer, unknown op */
    memset(pkt, 0, sizeof(*pkt));
    pkt->hdr.magic   = 0xDEADBEEFu;
    pkt->hdr.version = ASI_AGX_UAPI_VERSION;
    pkt->hdr.op      = ASI_AGX_OP_GET_PARAMS;
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, sizeof(asi_agx_escape_hdr_t), 220ULL) ==
          ASI_AGX_ERR_BAD_MAGIC);

    pkt->hdr.magic   = ASI_AGX_ESC_MAGIC;
    pkt->hdr.version = 99u;
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, sizeof(asi_agx_escape_hdr_t), 220ULL) ==
          ASI_AGX_ERR_BAD_VERSION);

    pkt->hdr.version  = ASI_AGX_UAPI_VERSION;
    pkt->hdr.reserved = 1ULL;
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, sizeof(asi_agx_escape_hdr_t), 220ULL) ==
          ASI_AGX_ERR_INVALID_ARG);

    CHECK(agx_drm_bridge_dispatch(bridge, pkt, 8u, 220ULL) == ASI_AGX_ERR_BUFFER_TOO_SMALL);
    CHECK(drm_send(bridge, pkt, (asi_agx_op_t)999u, 0u, 220ULL) == ASI_AGX_ERR_UNSUPPORTED_OP);

    /* 8b. Cross-VM private BO bind rejected with PERMISSION */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm2_id;
    pkt->u.vm_bind.num_binds = 1u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ, .bo_handle = bo_priv,
        .bo_offset = 0ULL, .range = 0x4000ULL, .gpu_va = 0x300000000ULL
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 221ULL) == ASI_AGX_ERR_PERMISSION);

    /* 8c. Kernel carveout overlap & misaligned GPU VA rejected */
    pkt->u.vm_bind.vm_id = vm1_id;
    pkt->u.vm_bind.ops[0].bo_handle = bo_64k;
    pkt->u.vm_bind.ops[0].gpu_va    = vm1_kstart;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 222ULL) == ASI_AGX_ERR_PERMISSION);
    pkt->u.vm_bind.ops[0].gpu_va = 0x200300100ULL; /* Not 16 KiB aligned */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 223ULL) == ASI_AGX_ERR_MISALIGNED);

    /* 8d. Invalid handles & busy-destroy guards */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_destroy.bo_handle = bo_2mb; /* Still bound -> BUSY */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_DESTROY,
                   (uint32_t)sizeof(asi_agx_bo_destroy_t), 224ULL) == ASI_AGX_ERR_BUSY);
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_destroy.vm_id = vm1_id; /* Queue q1 still attached -> BUSY */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_DESTROY,
                   (uint32_t)sizeof(asi_agx_vm_destroy_t), 225ULL) == ASI_AGX_ERR_BUSY);
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.sync_wait.count      = 1u;
    pkt->u.sync_wait.handles[0] = 0xBEEFu; /* Unknown syncobj */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SYNCOBJ_WAIT,
                   (uint32_t)sizeof(asi_agx_syncobj_wait_t), 226ULL) == ASI_AGX_ERR_INVALID_HANDLE);

    /* 9. Clean unbind -> QUEUE_DESTROY -> BO_DESTROY -> VM_DESTROY teardown */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm1_id;
    pkt->u.vm_bind.num_binds = 4u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){ .flags = ASI_AGX_BIND_UNBIND, .range = 0x200000ULL, .gpu_va = va_2mb };
    pkt->u.vm_bind.ops[1] = (asi_agx_vm_bind_op_t){ .flags = ASI_AGX_BIND_UNBIND, .range = 0x10000ULL,  .gpu_va = va_64k };
    pkt->u.vm_bind.ops[2] = (asi_agx_vm_bind_op_t){ .flags = ASI_AGX_BIND_UNBIND, .range = 0x4000ULL,   .gpu_va = va_priv };
    pkt->u.vm_bind.ops[3] = (asi_agx_vm_bind_op_t){ .flags = ASI_AGX_BIND_UNBIND, .range = 0x10000ULL,  .gpu_va = va_sparse };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 230ULL) == ASI_AGX_OK);
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm1_id, va_2mb, &r_pa, &r_pte));

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.queue_destroy.queue_id = q1_id;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_QUEUE_DESTROY,
                   (uint32_t)sizeof(asi_agx_queue_destroy_t), 231ULL) == ASI_AGX_OK);

    const uint32_t bos_to_free[3] = { bo_2mb, bo_64k, bo_priv };
    for (uint32_t i = 0u; i < 3u; ++i) {
        memset(pkt, 0, sizeof(*pkt));
        pkt->u.bo_destroy.bo_handle = bos_to_free[i];
        CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_DESTROY,
                       (uint32_t)sizeof(asi_agx_bo_destroy_t), 232ULL + i) == ASI_AGX_OK);
    }

    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_destroy.vm_id = vm1_id;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_DESTROY,
                   (uint32_t)sizeof(asi_agx_vm_destroy_t), 235ULL) == ASI_AGX_OK);
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_destroy.vm_id = vm2_id;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_DESTROY,
                   (uint32_t)sizeof(asi_agx_vm_destroy_t), 236ULL) == ASI_AGX_OK);

    agx_drm_bridge_stats_t bstats;
    agx_drm_bridge_get_stats(bridge, &bstats);
    CHECK(bstats.active_vms == 0u && bstats.active_bos == 0u && bstats.active_queues == 0u);
    CHECK(ctx_mgr->active_user_contexts == 0u);
    CHECK(bstats.submits_processed == 1u && bstats.turbo_boost_triggers >= 1u);

    agx_drm_bridge_shutdown(bridge);

    /* 10. External USB-C DisplayPort Alt-Mode Target #1 Hotplug State Machine */
    CHECK(AGX_MAX_TARGETS >= 4u);
    CHECK(AGX_KMDOD_MAX_CHILDREN >= 4u);
    CHECK(AGX_KMDOD_MAX_VIEWS >= 4u);
    CHECK(AGX_KMDOD_MAX_CHILDREN == AGX_MAX_TARGETS);
    agx_wddm_adapter_ctrl_t wctrl;
    CHECK(agx_wddm_ctrl_init(&wctrl, g14g, &gov, fw_mgr, NULL,
                             2560u, 1664u, 60u, 1000000ULL));

    agx_wddm_display_target_t t0, t1;
    CHECK(agx_wddm_get_target_state(&wctrl, AGX_TARGET_INTERNAL_EDP, &t0));
    CHECK(agx_wddm_get_target_state(&wctrl, AGX_TARGET_EXTERNAL_DP, &t1));
    CHECK(t0.connected && t0.active && t0.width == 2560u && t0.height == 1664u && t0.refresh_hz == 60u);
    CHECK(!t1.connected && !t1.active && t1.hotplug_capable);
    CHECK(t1.max_width == 3840u && t1.max_height == 2160u && t1.max_refresh_hz == 120u);

    /* Connect 4K@60Hz external USB-C DP Alt-Mode monitor */
    CHECK(agx_wddm_notify_external_display_hotplug(&wctrl, true, 3840u, 2160u, 60u));
    CHECK(agx_wddm_get_target_state(&wctrl, AGX_TARGET_EXTERNAL_DP, &t1));
    CHECK(t1.connected && t1.active && t1.width == 3840u && t1.height == 2160u &&
          t1.refresh_hz == 60u && t1.connect_count == 1u);

    /* Upgrade to 4K@120Hz external DP monitor */
    CHECK(agx_wddm_notify_external_display_hotplug(&wctrl, true, 3840u, 2160u, 120u));
    CHECK(agx_wddm_get_target_state(&wctrl, AGX_TARGET_EXTERNAL_DP, &t1));
    CHECK(t1.connected && t1.refresh_hz == 120u && t1.connect_count == 2u);

    /* Reject out-of-bounds modes (>3840x2160, >120Hz, 0Hz, 0x0) without disturbing state */
    CHECK(!agx_wddm_notify_external_display_hotplug(&wctrl, true, 7680u, 4320u, 60u));
    CHECK(!agx_wddm_notify_external_display_hotplug(&wctrl, true, 3840u, 2160u, 240u));
    CHECK(!agx_wddm_notify_external_display_hotplug(&wctrl, true, 0u, 2160u, 60u));
    CHECK(!agx_wddm_notify_external_display_hotplug(&wctrl, true, 1920u, 1080u, 0u));

    /* Disconnect Target 1 -> verify Target 0 internal Retina panel stayed 100% untouched! */
    CHECK(agx_wddm_notify_external_display_hotplug(&wctrl, false, 0u, 0u, 0u));
    CHECK(agx_wddm_get_target_state(&wctrl, AGX_TARGET_INTERNAL_EDP, &t0));
    CHECK(agx_wddm_get_target_state(&wctrl, AGX_TARGET_EXTERNAL_DP, &t1));
    CHECK(!t1.connected && !t1.active && t1.width == 0u && t1.height == 0u &&
          t1.disconnect_count == 1u);
    CHECK(t0.connected && t0.active && t0.width == 2560u && t0.height == 1664u &&
          t0.refresh_hz == 60u && t0.hotplug_epoch == 0ULL);

    free(pkt);
    free(bridge);
    free(fw_mgr);
    free(leaf_pool);
    free(ctx_mgr);
    ++g_tests_passed;
}

/* ==========================================================================
 * Test 10: Red-Team Security Fuzzing, Overflow Guards, Partial-Bind Atomicity,
 *          GPU UAF Split Protection, TDR TVB/OOO-Fence Self-Healing & Targets
 * ========================================================================== */
static void test_security_fuzzing_and_boundary_hardening(void) {
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    const agx_hw_profile_t *g14g  = agx_hw_profile_by_id(AGX_PROFILE_G14G_T8112);
    CHECK(t6041 != NULL && g14g != NULL);

    agx_uat_context_mgr_t *ctx_mgr =
        (agx_uat_context_mgr_t *)calloc(1u, sizeof(agx_uat_context_mgr_t));
    agx_uat_leaf_table_t *leaf_pool =
        (agx_uat_leaf_table_t *)calloc(AGX_DRM_DEFAULT_LEAF_POOL,
                                       sizeof(agx_uat_leaf_table_t));
    agx_fw_queue_mgr_t *fw_mgr =
        (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
    agx_drm_bridge_t *bridge =
        (agx_drm_bridge_t *)calloc(1u, sizeof(agx_drm_bridge_t));
    drm_escape_pkt_t *pkt =
        (drm_escape_pkt_t *)calloc(1u, sizeof(drm_escape_pkt_t));
    CHECK(ctx_mgr != NULL && leaf_pool != NULL && fw_mgr != NULL &&
          bridge != NULL && pkt != NULL);

    agx_vmid_policy_t vmid = agx_vmid_policy_default(0x10000000000ULL);
    CHECK(agx_uat_ctx_mgr_init(ctx_mgr, g14g, &vmid) == AGX_UAT_OK);
    CHECK(agx_fw_queue_mgr_init(fw_mgr, g14g, NULL) == AGX_FW_OK);

    agx_power_governor_t gov;
    CHECK(agx_power_gov_init(&gov, g14g, AGX_PWR_MODE_BALANCED));
    CHECK(agx_power_gov_apply_initdata(&gov, NULL));
    CHECK(agx_drm_bridge_init(bridge, g14g, ctx_mgr, fw_mgr, &gov,
                              leaf_pool, AGX_DRM_DEFAULT_LEAF_POOL, NULL));

    /* 1. Escape envelope fuzzing: NULL, unaligned, truncated, payload_size overflow, MBZ */
    CHECK(agx_drm_bridge_dispatch(bridge, NULL, 64u, 10ULL) == ASI_AGX_ERR_INVALID_ARG);
    uint8_t raw_unaligned[128];
    memset(raw_unaligned, 0, sizeof(raw_unaligned));
    CHECK(agx_drm_bridge_dispatch(bridge, raw_unaligned + 1u, 64u, 10ULL) == ASI_AGX_ERR_MISALIGNED);
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, 0u, 10ULL) == ASI_AGX_ERR_BUFFER_TOO_SMALL);
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, (uint32_t)sizeof(asi_agx_escape_hdr_t) - 1u, 10ULL) ==
          ASI_AGX_ERR_BUFFER_TOO_SMALL);

    /* Integer overflow probe: sizeof(hdr) + hdr->payload_size with payload_size = UINT32_MAX */
    memset(pkt, 0, sizeof(*pkt));
    pkt->hdr.magic        = ASI_AGX_ESC_MAGIC;
    pkt->hdr.version      = ASI_AGX_UAPI_VERSION;
    pkt->hdr.op           = ASI_AGX_OP_VM_CREATE;
    pkt->hdr.payload_size = UINT32_MAX;
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, (uint32_t)sizeof(*pkt), 10ULL) ==
          ASI_AGX_ERR_BUFFER_TOO_SMALL);

    /* Non-zero header flags MBZ check */
    pkt->hdr.payload_size = (uint32_t)sizeof(asi_agx_vm_create_t);
    pkt->hdr.flags        = 0x1u;
    CHECK(agx_drm_bridge_dispatch(bridge, pkt, (uint32_t)sizeof(*pkt), 10ULL) ==
          ASI_AGX_ERR_INVALID_ARG);

    /* Truncated per-opcode payload rejected */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t) - 1u, 11ULL) ==
          ASI_AGX_ERR_BUFFER_TOO_SMALL);
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t) - 1u, 12ULL) ==
          ASI_AGX_ERR_BUFFER_TOO_SMALL);

    /* Create a valid VM for downstream negative tests */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_create.owner_pid = 4242ULL;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_CREATE,
                   (uint32_t)sizeof(asi_agx_vm_create_t), 15ULL) == ASI_AGX_OK);
    const uint32_t vm_id    = pkt->u.vm_create.vm_id;
    const uint64_t kstart   = pkt->u.vm_create.kernel_start;

    /* 2. BO_CREATE overflow & Ring 0 arbitrary physical address attack rejection */
    const uint64_t bad_bo_sizes[] = {
        0ULL,
        UINT64_MAX,
        UINT64_MAX - 0x3FFFULL,
        UINT64_MAX - 0x1ULL,
        AGX_DRM_MAX_BO_SIZE + 1ULL
    };
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(bad_bo_sizes) / sizeof(bad_bo_sizes[0])); ++i) {
        memset(pkt, 0, sizeof(*pkt));
        pkt->u.bo_create.size = bad_bo_sizes[i];
        CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_CREATE,
                       (uint32_t)sizeof(asi_agx_bo_create_t), 20ULL + i) ==
              ASI_AGX_ERR_OUT_OF_RANGE);
    }

    /* Ring 0 physical memory DMA escalation probe: non-zero phys_addr_hint MUST be rejected */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_create.size           = 0x10000ULL;
    pkt->u.bo_create.phys_addr_hint = g14g->sgx.base; /* Attempt to map SGX MMIO BAR! */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_CREATE,
                   (uint32_t)sizeof(asi_agx_bo_create_t), 30ULL) == ASI_AGX_ERR_PERMISSION);

    /* Allocate valid 64 KiB BO */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_create.size  = 0x10000ULL;
    pkt->u.bo_create.flags = ASI_AGX_BO_FLAG_COHERENT;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_CREATE,
                   (uint32_t)sizeof(asi_agx_bo_create_t), 31ULL) == ASI_AGX_OK);
    const uint32_t bo64 = pkt->u.bo_create.bo_handle;

    /* 3. VM_BIND integer overflows, contradictory flags, partial-failure atomicity & UAF split */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 0u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 40ULL) == ASI_AGX_ERR_INVALID_ARG);
    pkt->u.vm_bind.num_binds = ASI_AGX_MAX_BINDS_PER_OP + 1u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 41ULL) == ASI_AGX_ERR_INVALID_ARG);

    /* bo_offset + range overflow */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 1u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ, .bo_handle = bo64,
        .bo_offset = UINT64_MAX - 0x3FFFULL, .range = 0x8000ULL, .gpu_va = 0x200000000ULL
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 42ULL) == ASI_AGX_ERR_OUT_OF_RANGE);

    /* gpu_va + range overflow */
    pkt->u.vm_bind.ops[0].bo_offset = 0ULL;
    pkt->u.vm_bind.ops[0].gpu_va    = UINT64_MAX - 0x3FFFULL;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 43ULL) == ASI_AGX_ERR_OUT_OF_RANGE);

    /* Contradictory UNBIND | WRITE flags rejected */
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_UNBIND | ASI_AGX_BIND_WRITE, .bo_handle = 0u,
        .bo_offset = 0ULL, .range = 0x4000ULL, .gpu_va = 0x200000000ULL
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 44ULL) == ASI_AGX_ERR_INVALID_ARG);

    /* Partial-failure atomicity: op #0 & #1 valid, op #2 invalid -> ZERO PTEs or refcount drift! */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 3u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ | ASI_AGX_BIND_WRITE, .bo_handle = bo64,
        .bo_offset = 0ULL, .range = 0x10000ULL, .gpu_va = 0x200000000ULL
    };
    pkt->u.vm_bind.ops[1] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ, .bo_handle = bo64,
        .bo_offset = 0ULL, .range = 0x4000ULL, .gpu_va = 0x200100000ULL
    };
    pkt->u.vm_bind.ops[2] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ, .bo_handle = 0x9999u, /* Invalid handle on op #2! */
        .bo_offset = 0ULL, .range = 0x4000ULL, .gpu_va = 0x200200000ULL
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 45ULL) == ASI_AGX_ERR_INVALID_HANDLE);
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm_id, 0x200000000ULL, NULL, NULL));
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm_id, 0x200100000ULL, NULL, NULL));
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_info.bo_handle = bo64;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_GET_INFO,
                   (uint32_t)sizeof(asi_agx_bo_get_info_t), 46ULL) == ASI_AGX_OK);
    CHECK(pkt->u.bo_info.bind_count == 0u);

    /* Leaf-pool exhaustion atomicity: 5 distinct 32 MiB leaves when pool holds 4 -> NO_MEMORY & 0 leaked! */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 5u;
    for (uint32_t i = 0u; i < 5u; ++i) {
        pkt->u.vm_bind.ops[i] = (asi_agx_vm_bind_op_t){
            .flags = ASI_AGX_BIND_READ, .bo_handle = bo64,
            .bo_offset = 0ULL, .range = 0x4000ULL,
            .gpu_va = 0x200000000ULL + (uint64_t)i * AGX_UAT_LEAF_SPAN_BYTES
        };
    }
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 47ULL) == ASI_AGX_ERR_NO_MEMORY);
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm_id, 0x200000000ULL, NULL, NULL));
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_info.bo_handle = bo64;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_GET_INFO,
                   (uint32_t)sizeof(asi_agx_bo_get_info_t), 48ULL) == ASI_AGX_OK);
    CHECK(pkt->u.bo_info.bind_count == 0u);

    /* Partial-unbind GPU DMA UAF prevention: bind 64 KiB, unbind middle 16 KiB -> split! */
    const uint64_t va_uaf = 0x200000000ULL;
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 1u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_READ | ASI_AGX_BIND_WRITE, .bo_handle = bo64,
        .bo_offset = 0ULL, .range = 0x10000ULL, .gpu_va = va_uaf
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 49ULL) == ASI_AGX_OK);

    /* Unbind middle 16 KiB [va_uaf+16K, va_uaf+32K) */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 1u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_UNBIND, .range = 0x4000ULL, .gpu_va = va_uaf + 0x4000ULL
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 50ULL) == ASI_AGX_OK);
    CHECK(agx_drm_bridge_resolve_va(bridge, vm_id, va_uaf, NULL, NULL));
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm_id, va_uaf + 0x4000ULL, NULL, NULL));
    CHECK(agx_drm_bridge_resolve_va(bridge, vm_id, va_uaf + 0x8000ULL, NULL, NULL));

    /* BO MUST remain pinned (bind_count == 2) so BO_DESTROY cannot cause GPU UAF! */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.bo_destroy.bo_handle = bo64;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_BO_DESTROY,
                   (uint32_t)sizeof(asi_agx_bo_destroy_t), 51ULL) == ASI_AGX_ERR_BUSY);

    /* Huge 256 GiB unbind completes in O(leaf_pool_count) without DoS & releases both tails */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.vm_bind.vm_id     = vm_id;
    pkt->u.vm_bind.num_binds = 1u;
    pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
        .flags = ASI_AGX_BIND_UNBIND, .range = 0x4000000000ULL, .gpu_va = va_uaf
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_VM_BIND,
                   (uint32_t)sizeof(asi_agx_vm_bind_t), 52ULL) == ASI_AGX_OK);
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm_id, va_uaf, NULL, NULL));
    CHECK(!agx_drm_bridge_resolve_va(bridge, vm_id, va_uaf + 0x8000ULL, NULL, NULL));

    /* 4. QUEUE_CREATE & SUBMIT kernel carveout & bounds hardening */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.queue_create.flags         = ASI_AGX_QUEUE_CAP_ALL;
    pkt->u.queue_create.vm_id         = vm_id;
    pkt->u.queue_create.priority      = ASI_AGX_PRIORITY_MEDIUM;
    pkt->u.queue_create.usc_exec_base = kstart; /* Inside kernel VA carveout -> PERMISSION */
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_QUEUE_CREATE,
                   (uint32_t)sizeof(asi_agx_queue_create_t), 60ULL) == ASI_AGX_ERR_PERMISSION);

    pkt->u.queue_create.usc_exec_base = va_uaf;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_QUEUE_CREATE,
                   (uint32_t)sizeof(asi_agx_queue_create_t), 61ULL) == ASI_AGX_OK);
    const uint32_t qid = pkt->u.queue_create.queue_id;

    /* frag_cmd_gpu_va inside kernel carveout -> PERMISSION */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.submit.queue_id  = qid;
    pkt->u.submit.cmd_count = 1u;
    pkt->u.submit.cmds[0] = (asi_agx_submit_cmd_t){
        .cmd_kind = ASI_AGX_CMD_RENDER_TA_3D,
        .vdm_or_cdm_gpu_va = va_uaf,
        .frag_cmd_gpu_va   = kstart,
        .cmd_bytes = 0x100u, .frag_cmd_bytes = 0x100u,
        .vdm_barrier = ASI_AGX_BARRIER_NONE, .cdm_barrier = ASI_AGX_BARRIER_NONE
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 62ULL) == ASI_AGX_ERR_PERMISSION);

    /* frag_cmd_gpu_va == 0 with frag_cmd_bytes spilling into kernel carveout -> PERMISSION */
    pkt->u.submit.cmds[0].vdm_or_cdm_gpu_va = kstart - 0x4000ULL;
    pkt->u.submit.cmds[0].frag_cmd_gpu_va   = 0ULL;
    pkt->u.submit.cmds[0].cmd_bytes         = 0x100u;
    pkt->u.submit.cmds[0].frag_cmd_bytes    = 0x8000u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 63ULL) == ASI_AGX_ERR_PERMISSION);

    /* Non-zero cmd.pad & out-of-range counts rejected */
    pkt->u.submit.cmds[0].vdm_or_cdm_gpu_va = va_uaf;
    pkt->u.submit.cmds[0].frag_cmd_bytes    = 0x100u;
    pkt->u.submit.cmds[0].pad               = 1u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 64ULL) == ASI_AGX_ERR_INVALID_ARG);
    pkt->u.submit.cmds[0].pad               = 0u;
    pkt->u.submit.cmd_count                 = ASI_AGX_MAX_SUBMIT_CMDS + 1u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 65ULL) == ASI_AGX_ERR_INVALID_ARG);
    pkt->u.submit.cmd_count                 = 1u;
    pkt->u.submit.in_sync_count             = ASI_AGX_MAX_SUBMIT_SYNCS + 1u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 66ULL) == ASI_AGX_ERR_INVALID_ARG);

    /* SYNCOBJ_WAIT bounds check */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.sync_wait.count = ASI_AGX_MAX_WAIT_HANDLES + 1u;
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SYNCOBJ_WAIT,
                   (uint32_t)sizeof(asi_agx_syncobj_wait_t), 67ULL) == ASI_AGX_ERR_INVALID_ARG);

    /* 5. TDR recovery releases stuck TVB reservations & survives 300+ OOO completions */
    memset(pkt, 0, sizeof(*pkt));
    pkt->u.submit.queue_id       = qid;
    pkt->u.submit.cmd_count      = 1u;
    pkt->u.submit.submit_tick_ms = 1000ULL;
    pkt->u.submit.cmds[0] = (asi_agx_submit_cmd_t){
        .cmd_kind = ASI_AGX_CMD_RENDER_TA_3D,
        .vdm_or_cdm_gpu_va = va_uaf, .cmd_bytes = 0x200u,
        .width_px = 3840u, .height_px = 2160u, .estimated_primitives = 65536u,
        .vdm_barrier = ASI_AGX_BARRIER_NONE, .cdm_barrier = ASI_AGX_BARRIER_NONE
    };
    CHECK(drm_send(bridge, pkt, ASI_AGX_OP_SUBMIT,
                   (uint32_t)sizeof(asi_agx_submit_t), 1000ULL) == ASI_AGX_OK);
    CHECK(fw_mgr->tvb.reserved_blocks > 0u && bridge->reserved_tvb_outstanding > 0u);

    /* Trigger TDR timeout at t=3500ms -> recover -> verify TVB reservations cleared cleanly! */
    agx_wddm_adapter_ctrl_t wctrl;
    CHECK(agx_wddm_ctrl_init(&wctrl, g14g, &gov, fw_mgr, NULL, 2560u, 1664u, 60u, 1000ULL));
    CHECK(agx_fw_check_hang(fw_mgr, 3500ULL, NULL, NULL, NULL));
    CHECK(agx_wddm_reset_from_timeout(&wctrl, 3505ULL, true, NULL, 0u, NULL) == AGX_FW_OK);
    CHECK(agx_wddm_restart_from_timeout(&wctrl, 3510ULL, 3510000000ULL));
    CHECK(fw_mgr->inflight_count == 0u);
    CHECK(fw_mgr->tvb.reserved_blocks == 0u); /* No stuck TVB blocks after TDR! */

    /* OOO retired-fence compaction stress: 1 hung TA job + 300 OOO Compute completions (>256!) */
    agx_fw_queue_mgr_t *ooo_mgr = (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
    CHECK(ooo_mgr != NULL);
    CHECK(agx_fw_queue_mgr_init(ooo_mgr, t6041, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(ooo_mgr, AGX_FW_CHAN_TA, 0x100000000ULL, 0x100010000ULL,
                              NULL, NULL, 16u, 0u, NULL, NULL, NULL) == AGX_FW_OK);
    CHECK(agx_fw_channel_bind(ooo_mgr, AGX_FW_CHAN_COMPUTE, 0x100020000ULL, 0x100030000ULL,
                              NULL, NULL, 16u, 1u, NULL, NULL, NULL) == AGX_FW_OK);
    agx_fw_work_desc_t hung_ta = {
        .channel = AGX_FW_CHAN_TA, .context_id = 3u,
        .work_cmd_gpu_va = 0x200000000ULL, .work_cmd_bytes = 0x100u,
        .wddm_monitored_fence = 1ULL, .submit_tick_ms = 100ULL, .timeout_ms = 2000ULL
    };
    CHECK(agx_fw_submit_work(ooo_mgr, &hung_ta, NULL) == AGX_FW_OK);
    for (uint32_t k = 0u; k < 300u; ++k) {
        agx_fw_work_desc_t cp = {
            .channel = AGX_FW_CHAN_COMPUTE, .context_id = 4u,
            .work_cmd_gpu_va = 0x200010000ULL, .work_cmd_bytes = 0x100u,
            .wddm_monitored_fence = 2ULL + (uint64_t)k, .submit_tick_ms = 200ULL + k,
            .timeout_ms = 2000ULL
        };
        agx_fw_submit_receipt_t rec;
        CHECK(agx_fw_submit_work(ooo_mgr, &cp, &rec) == AGX_FW_OK);
        CHECK(agx_fw_notify_hw_progress(ooo_mgr, AGX_FW_CHAN_COMPUTE,
                                        rec.hw_stamp, rec.new_cpu_wptr) == AGX_FW_OK);
        CHECK(agx_fw_poll_completions(ooo_mgr, NULL, 0u) == 1u);
    }
    /* Watermark held at 0 while fence 1 is pending, and retired_ooo compacted to 1 slot! */
    CHECK(ooo_mgr->completed_wddm_fence == 0ULL);
    CHECK(ooo_mgr->retired_ooo_count == 1u);
    CHECK(agx_fw_check_hang(ooo_mgr, 5000ULL, NULL, NULL, NULL));
    CHECK(agx_fw_tdr_recover(ooo_mgr, 5005ULL, false, NULL, 0u, NULL) == AGX_FW_OK);
    CHECK(ooo_mgr->completed_wddm_fence == 301ULL); /* Zero dropped OOO fences! */
    CHECK(ooo_mgr->retired_ooo_count == 0u);

    /* TVB reserve overflow guard: UINT32_MAX dimensions/primitives must not overflow or loop */
    uint32_t tvb_blocks = 0u;
    CHECK(agx_fw_tvb_reserve_for_scene(ooo_mgr, UINT32_MAX, UINT32_MAX, UINT32_MAX, &tvb_blocks) == AGX_FW_OK);
    CHECK(tvb_blocks == ooo_mgr->tvb.max_blocks);
    agx_fw_tvb_release_scene(ooo_mgr, tvb_blocks);
    CHECK(ooo_mgr->tvb.reserved_blocks == 0u);

    /* Power governor signed-overflow guard with corrupted UINT32_MAX telemetry */
    agx_power_telemetry_sample_t bad_telem;
    memset(&bad_telem, 0, sizeof(bad_telem));
    bad_telem.now_ms          = 9000ULL;
    bad_telem.inflight_3d     = 4u;
    bad_telem.frame_time_us   = UINT32_MAX;
    bad_telem.target_frame_us = 16667u;
    bad_telem.avg_power_mw    = UINT32_MAX;
    bad_telem.die_temp_mc     = 110000u;
    uint32_t gov_ps = 0u;
    (void)agx_power_gov_tick(&gov, &bad_telem, &gov_ps);
    CHECK(gov.power_integral_mw >= 0 && gov.power_integral_mw <= (int32_t)g14g->power.max_power_mw);

    /* UAT zerocopy wraparound / partial-mutation guard */
    agx_uat_leaf_table_t *test_leaf =
        (agx_uat_leaf_table_t *)calloc(1u, sizeof(agx_uat_leaf_table_t));
    CHECK(test_leaf != NULL);
    CHECK(agx_uat_leaf_init(test_leaf, g14g, 1u, 0x200000000ULL, 0x80000000ULL) == AGX_UAT_OK);
    const uint64_t pa_lim = 1ULL << g14g->uat_pa_bits;
    agx_uat_packer_diag_t udiag;
    CHECK(agx_uat_map_unified_zerocopy(test_leaf, 0u, 2u, pa_lim - AGX_UAT_PAGE_SIZE,
                                       0u, true, &udiag) == AGX_UAT_ERR_OUT_OF_RANGE);
    CHECK(test_leaf->mapped_uat_count == 0u); /* Zero partial PTEs leaked! */

    /* Invalid Target ID & MPO overflow guards */
    agx_wddm_display_target_t bad_t;
    CHECK(!agx_wddm_get_target_state(&wctrl, AGX_MAX_TARGETS, &bad_t));
    CHECK(!agx_wddm_get_target_state(&wctrl, UINT32_MAX, &bad_t));
    agx_wddm_mpo_plane_t mpo_ovf = {
        .enabled = true, .src_width = 0x80000000u, .src_height = 0x80000000u,
        .dst_width = 1920u, .dst_height = 1080u, .format = DCP_FMT_X2R10G10B10,
        .phys_addr = 0x100000000ULL, .size_bytes = 0x800000ULL
    };
    bool mpo_ok = false;
    CHECK(agx_wddm_check_mpo(&wctrl, &mpo_ovf, 1u, &mpo_ok) && mpo_ok);

    agx_drm_bridge_shutdown(bridge);
    free(test_leaf);
    free(ooo_mgr);
    free(pkt);
    free(bridge);
    free(fw_mgr);
    free(leaf_pool);
    free(ctx_mgr);
    ++g_tests_passed;
}

typedef struct test_audio_hook_log {
    uint32_t events;
    uint32_t last_target_id;
    bool     last_connected;
    uint32_t last_sample_rate_hz;
    uint8_t  last_channels;
    uint8_t  last_ca_byte;
} test_audio_hook_log_t;

static bool test_on_audio_infoframe(void *ctx,
                                    uint32_t target_id,
                                    const agx_dcp_audio_infoframe_t *infoframe,
                                    bool jack_connected) {
    test_audio_hook_log_t *log = (test_audio_hook_log_t *)ctx;
    if (jack_connected && (infoframe == NULL || !agx_dcp_audio_validate_infoframe(infoframe))) {
        return false;
    }
    log->events++;
    log->last_target_id = target_id;
    log->last_connected = jack_connected;
    if (infoframe != NULL && infoframe->valid) {
        log->last_sample_rate_hz = infoframe->sample_rate_hz;
        log->last_channels       = infoframe->channels;
        log->last_ca_byte        = infoframe->packet[7];
    }
    return true;
}

/* ==========================================================================
 * Test 11: Multi-Child VidPn Topology (AGX_KMDOD_MAX_CHILDREN >= 4),
 *          Multi-Display HPD Connect/Disconnect, ProMotion/VRR & HDR10
 *          Mode Negotiation, DCP Audio Hooks & Fail-Closed Invalid Child IDs
 * ========================================================================== */
static void test_multichild_vidpn_hpd_promotion_hdr_and_audio(void) {
    CHECK(AGX_KMDOD_MAX_CHILDREN >= 4u);
    CHECK(AGX_KMDOD_MAX_VIEWS >= 4u);
    CHECK(AGX_KMDOD_MAX_CHILDREN == AGX_MAX_TARGETS);

    const agx_hw_profile_t *t8112 = agx_hw_profile_by_id(AGX_PROFILE_G14G_T8112);
    const agx_hw_profile_t *t8132 = agx_hw_profile_by_id(AGX_PROFILE_G16G_T8132);
    const agx_hw_profile_t *t6041 = agx_hw_profile_by_id(AGX_PROFILE_G16X_T6041);
    CHECK(t8112 != NULL && t8132 != NULL && t6041 != NULL);

    /* 11a. T8132 (Mac16,13 M4: disp0 + 2 external pipes dcpext0..1) */
    {
        agx_power_governor_t gov;
        CHECK(agx_power_gov_init(&gov, t8132, AGX_PWR_MODE_BALANCED));
        agx_fw_queue_mgr_t *fw = (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
        CHECK(fw != NULL);
        CHECK(agx_fw_queue_mgr_init(fw, t8132, NULL) == AGX_FW_OK);

        agx_wddm_adapter_ctrl_t ctrl;
        CHECK(agx_wddm_ctrl_init(&ctrl, t8132, &gov, fw, NULL,
                                 2560u, 1664u, 60u, 1000000ULL));

        /* Clean single-panel default: only Child 0 connected, strictly 0 -> 0 allowed */
        CHECK(agx_wddm_get_connected_target_count(&ctrl) == 1u);
        CHECK(agx_wddm_validate_vidpn_path(&ctrl, 0u, 0u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 1u, 0u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 0u, 1u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 1u, 1u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 2u, 2u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 3u, 3u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, AGX_KMDOD_MAX_VIEWS, 0u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 0u, AGX_KMDOD_MAX_CHILDREN));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, UINT32_MAX, UINT32_MAX));

        /* T8132 exposes 2 external hardware pipes (Target 1 & Target 2); Target 3 fails closed! */
        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_0, true,
                                             AGX_TARGET_KIND_EXTERNAL_DP,
                                             3840u, 2160u, 120u, true, true));
        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_1, true,
                                             AGX_TARGET_KIND_EXTERNAL_HDMI,
                                             2560u, 1440u, 60u, false, false));
        CHECK(!agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_2, true,
                                              AGX_TARGET_KIND_EXTERNAL_DP,
                                              1920u, 1080u, 60u, false, false));
        CHECK(!agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_INTERNAL_EDP, false,
                                              AGX_TARGET_KIND_INTERNAL_EDP,
                                              0u, 0u, 0u, false, false));
        CHECK(!agx_wddm_notify_target_hotplug(&ctrl, AGX_KMDOD_MAX_CHILDREN, true,
                                              AGX_TARGET_KIND_EXTERNAL_DP,
                                              1920u, 1080u, 60u, false, false));
        CHECK(agx_wddm_get_connected_target_count(&ctrl) == 3u);
        CHECK(agx_wddm_validate_vidpn_path(&ctrl, 0u, 0u));
        CHECK(agx_wddm_validate_vidpn_path(&ctrl, 1u, 1u));
        CHECK(agx_wddm_validate_vidpn_path(&ctrl, 2u, 2u));
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 3u, 3u));

        /* Scanline works for connected targets 0..2, fails closed for disconnected 3 & invalid 4 */
        bool vblank = false;
        uint32_t line = 0u;
        CHECK(agx_wddm_get_target_scanline(&ctrl, 0u, 5000000ULL, &vblank, &line));
        CHECK(agx_wddm_get_target_scanline(&ctrl, 1u, 5000000ULL, &vblank, &line));
        CHECK(agx_wddm_get_target_scanline(&ctrl, 2u, 5000000ULL, &vblank, &line));
        CHECK(!agx_wddm_get_target_scanline(&ctrl, 3u, 5000000ULL, &vblank, &line));
        CHECK(!agx_wddm_get_target_scanline(&ctrl, AGX_KMDOD_MAX_CHILDREN, 5000000ULL, &vblank, &line));

        free(fw);
    }

    /* 11b. T8112 (Mac14,2 M2: disp0 + 1 external pipe dcpext0; Targets 2 & 3 fail closed) */
    {
        agx_power_governor_t gov;
        CHECK(agx_power_gov_init(&gov, t8112, AGX_PWR_MODE_BALANCED));
        agx_fw_queue_mgr_t *fw = (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
        CHECK(fw != NULL);
        CHECK(agx_fw_queue_mgr_init(fw, t8112, NULL) == AGX_FW_OK);

        agx_wddm_adapter_ctrl_t ctrl;
        CHECK(agx_wddm_ctrl_init(&ctrl, t8112, &gov, fw, NULL,
                                 2560u, 1664u, 60u, 1000000ULL));
        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_0, true,
                                             AGX_TARGET_KIND_EXTERNAL_DP,
                                             3840u, 2160u, 60u, false, true));
        CHECK(!agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_1, true,
                                              AGX_TARGET_KIND_EXTERNAL_DP,
                                              1920u, 1080u, 60u, false, false));
        CHECK(!agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_2, true,
                                              AGX_TARGET_KIND_EXTERNAL_HDMI,
                                              1920u, 1080u, 60u, false, false));
        CHECK(agx_wddm_get_connected_target_count(&ctrl) == 2u);
        free(fw);
    }

    /* 11c. T6041 (Mac16,5 M4 Max: disp0 + 3 external pipes dcpext0..2 = 4 active displays),
     *      ProMotion 120Hz/VRR & HDR10 negotiation, HPD isolation & DCP Audio InfoFrame hooks */
    {
        agx_power_governor_t gov;
        CHECK(agx_power_gov_init(&gov, t6041, AGX_PWR_MODE_BALANCED));
        agx_fw_queue_mgr_t *fw = (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
        CHECK(fw != NULL);
        CHECK(agx_fw_queue_mgr_init(fw, t6041, NULL) == AGX_FW_OK);

        agx_wddm_adapter_ctrl_t ctrl;
        CHECK(agx_wddm_ctrl_init(&ctrl, t6041, &gov, fw, NULL,
                                 3456u, 2234u, 120u, 1000000ULL));

        test_audio_hook_log_t alog;
        memset(&alog, 0, sizeof(alog));
        agx_dcp_audio_hooks_t ahooks = {
            .ctx                = &alog,
            .on_audio_infoframe = test_on_audio_infoframe
        };
        CHECK(agx_wddm_register_audio_hooks(&ctrl, &ahooks));

        /* Connect all 3 external displays (4 concurrent displays total!) */
        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_0, true,
                                             AGX_TARGET_KIND_EXTERNAL_DP,
                                             3840u, 2160u, 120u, true, true));
        CHECK(alog.events == 1u && alog.last_target_id == AGX_TARGET_EXTERNAL_0 &&
              alog.last_connected &&
              alog.last_sample_rate_hz == 48000u && alog.last_channels == 2u);

        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_1, true,
                                             AGX_TARGET_KIND_EXTERNAL_HDMI,
                                             2560u, 1440u, 60u, false, false));
        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_2, true,
                                             AGX_TARGET_KIND_EXTERNAL_DP,
                                             1920u, 1080u, 120u, true, false));
        CHECK(agx_wddm_get_connected_target_count(&ctrl) == 4u);

        for (uint32_t i = 0u; i < 4u; ++i) {
            CHECK(agx_wddm_validate_vidpn_path(&ctrl, i, i));
        }

        /* ProMotion 120Hz/VRR & HDR10 negotiation per child */
        CHECK(agx_wddm_set_target_mode(&ctrl, AGX_TARGET_INTERNAL_EDP, 3456u, 2234u, 120u, true));
        CHECK(agx_wddm_set_target_mode(&ctrl, AGX_TARGET_INTERNAL_EDP, 3456u, 2234u, 48u, true));
        CHECK(!agx_wddm_set_target_mode(&ctrl, AGX_TARGET_INTERNAL_EDP, 3456u, 2234u, 240u, false));

        /* Target 1 (4K@120 VRR+HDR): accepts 4K@120 HDR and 1440p@60 SDR; rejects 4K@144 */
        CHECK(agx_wddm_set_target_mode(&ctrl, AGX_TARGET_EXTERNAL_0, 3840u, 2160u, 120u, true));
        agx_wddm_display_target_t st1;
        CHECK(agx_wddm_get_target_state(&ctrl, AGX_TARGET_EXTERNAL_0, &st1));
        CHECK(st1.hdr_active && st1.bpc == 10u && st1.hpd.link_trained &&
              st1.hpd.link_rate_mbps >= AGX_DP_RATE_HBR3);
        CHECK(!agx_wddm_set_target_mode(&ctrl, AGX_TARGET_EXTERNAL_0, 3840u, 2160u, 144u, true));

        /* Target 2 (1440p@60 SDR HDMI): accepts 1440p@60 SDR; fails closed on HDR or 120 Hz! */
        CHECK(agx_wddm_set_target_mode(&ctrl, AGX_TARGET_EXTERNAL_1, 2560u, 1440u, 60u, false));
        CHECK(!agx_wddm_set_target_mode(&ctrl, AGX_TARGET_EXTERNAL_1, 2560u, 1440u, 60u, true));
        CHECK(!agx_wddm_set_target_mode(&ctrl, AGX_TARGET_EXTERNAL_1, 2560u, 1440u, 120u, false));

        /* Update Target 1 DCP Audio InfoFrame to 192 kHz 8ch 24-bit L-PCM */
        CHECK(agx_wddm_update_target_audio_infoframe(&ctrl, AGX_TARGET_EXTERNAL_0,
                                                     192000u, 8u, 24u, 0x13u));
        CHECK(alog.last_target_id == AGX_TARGET_EXTERNAL_0 &&
              alog.last_sample_rate_hz == 192000u && alog.last_channels == 8u &&
              alog.last_ca_byte == 0x13u);
        /* Fail-closed audio infoframe on Target 0 (internal), invalid ID, or bad rate */
        CHECK(!agx_wddm_update_target_audio_infoframe(&ctrl, AGX_TARGET_INTERNAL_EDP,
                                                      48000u, 2u, 16u, 0x00u));
        CHECK(!agx_wddm_update_target_audio_infoframe(&ctrl, AGX_KMDOD_MAX_CHILDREN,
                                                      48000u, 2u, 16u, 0x00u));
        CHECK(!agx_wddm_update_target_audio_infoframe(&ctrl, AGX_TARGET_EXTERNAL_0,
                                                      12345u, 2u, 16u, 0x00u));

        /* Unplug Target 2 (HDMI): Target 0, Target 1, Target 3 stay 100% untouched */
        CHECK(agx_wddm_notify_target_hotplug(&ctrl, AGX_TARGET_EXTERNAL_1, false,
                                             AGX_TARGET_KIND_EXTERNAL_HDMI,
                                             0u, 0u, 0u, false, false));
        CHECK(alog.last_target_id == AGX_TARGET_EXTERNAL_1 && !alog.last_connected);
        CHECK(agx_wddm_get_connected_target_count(&ctrl) == 3u);
        CHECK(!agx_wddm_validate_vidpn_path(&ctrl, 2u, 2u));
        CHECK(!agx_wddm_set_target_mode(&ctrl, AGX_TARGET_EXTERNAL_1, 1920u, 1080u, 60u, false));
        CHECK(!agx_wddm_update_target_audio_infoframe(&ctrl, AGX_TARGET_EXTERNAL_1,
                                                      48000u, 2u, 16u, 0x00u));

        agx_wddm_display_target_t st0, st3;
        CHECK(agx_wddm_get_target_state(&ctrl, AGX_TARGET_INTERNAL_EDP, &st0));
        CHECK(agx_wddm_get_target_state(&ctrl, AGX_TARGET_EXTERNAL_0, &st1));
        CHECK(agx_wddm_get_target_state(&ctrl, AGX_TARGET_EXTERNAL_2, &st3));
        CHECK(st0.connected && st0.active && st0.width == 3456u && st0.hdr_active);
        CHECK(st1.connected && st1.active && st1.width == 3840u && st1.refresh_hz == 120u);
        CHECK(st3.connected && st3.active && st3.width == 1920u && st3.refresh_hz == 120u);

        free(fw);
    }

    /* Live Mac16,13 M4 T8132 (G16G) ascwrap-v6 doorbell & 42-bit DRAM bridge PA verification */
    {
        const agx_hw_profile_t *t8132 = agx_hw_profile_by_id(AGX_PROFILE_G16G_T8132);
        CHECK(t8132 != NULL);

        mock_asc_mmio_t m4_mock;
        memset(&m4_mock, 0, sizeof(m4_mock));
        agx_asc_mmio_ops_t m4_ops = {
            .ctx             = &m4_mock,
            .read32          = mock_asc_read32,
            .write32         = NULL,
            .write64         = mock_asc_write64,
            .memory_barrier  = mock_asc_barrier,
            .quiesce_pipes   = mock_asc_quiesce,
            .resume_firmware = mock_asc_resume
        };
        agx_fw_queue_mgr_t *m4_fw =
            (agx_fw_queue_mgr_t *)calloc(1u, sizeof(agx_fw_queue_mgr_t));
        agx_uat_context_mgr_t *m4_ctx =
            (agx_uat_context_mgr_t *)calloc(1u, sizeof(agx_uat_context_mgr_t));
        agx_uat_leaf_table_t *m4_leaves =
            (agx_uat_leaf_table_t *)calloc(4u, sizeof(agx_uat_leaf_table_t));
        agx_drm_bridge_t *m4_bridge =
            (agx_drm_bridge_t *)calloc(1u, sizeof(agx_drm_bridge_t));
        drm_escape_pkt_t *m4_pkt =
            (drm_escape_pkt_t *)calloc(1u, sizeof(drm_escape_pkt_t));
        CHECK(m4_fw != NULL && m4_ctx != NULL && m4_leaves != NULL &&
              m4_bridge != NULL && m4_pkt != NULL);

        agx_vmid_policy_t m4_vmid = agx_vmid_policy_default(0x10000000000ULL);
        CHECK(agx_uat_ctx_mgr_init(m4_ctx, t8132, &m4_vmid) == AGX_UAT_OK);
        CHECK(agx_fw_queue_mgr_init(m4_fw, t8132, &m4_ops) == AGX_FW_OK);
        agx_power_governor_t m4_gov;
        CHECK(agx_power_gov_init(&m4_gov, t8132, AGX_PWR_MODE_BALANCED));
        CHECK(agx_drm_bridge_init(m4_bridge, t8132, m4_ctx, m4_fw, &m4_gov,
                                  m4_leaves, 4u, NULL));

        /* Verify T8132 synthetic bridge PAs live above 1 TiB M4 DRAM floor (0x10000000000) */
        CHECK(m4_bridge->next_bo_phys_addr >= 0x10000000000ULL);
        memset(m4_pkt, 0, sizeof(*m4_pkt));
        m4_pkt->u.vm_create.owner_pid = 8132ULL;
        CHECK(drm_send(m4_bridge, m4_pkt, ASI_AGX_OP_VM_CREATE,
                       (uint32_t)sizeof(asi_agx_vm_create_t), 1ULL) == ASI_AGX_OK);
        const uint32_t m4_vm_id = m4_pkt->u.vm_create.vm_id;
        const uint32_t m4_asid  = m4_pkt->u.vm_create.uat_asid;
        CHECK(m4_ctx->slots[m4_asid].ttbr0_pa >= 0x10000000000ULL);
        CHECK(m4_ctx->slots[m4_asid].ttbr1_pa >= 0x10000000000ULL);

        memset(m4_pkt, 0, sizeof(*m4_pkt));
        m4_pkt->u.bo_create.size  = 0x10000ULL;
        m4_pkt->u.bo_create.flags = ASI_AGX_BO_FLAG_COHERENT;
        CHECK(drm_send(m4_bridge, m4_pkt, ASI_AGX_OP_BO_CREATE,
                       (uint32_t)sizeof(asi_agx_bo_create_t), 2ULL) == ASI_AGX_OK);
        const uint32_t m4_bo = m4_pkt->u.bo_create.bo_handle;

        memset(m4_pkt, 0, sizeof(*m4_pkt));
        m4_pkt->u.vm_bind.vm_id     = m4_vm_id;
        m4_pkt->u.vm_bind.num_binds = 1u;
        m4_pkt->u.vm_bind.ops[0] = (asi_agx_vm_bind_op_t){
            .flags     = ASI_AGX_BIND_READ | ASI_AGX_BIND_WRITE,
            .bo_handle = m4_bo,
            .bo_offset = 0ULL,
            .range     = 0x10000ULL,
            .gpu_va    = 0x200000000ULL
        };
        CHECK(drm_send(m4_bridge, m4_pkt, ASI_AGX_OP_VM_BIND,
                       (uint32_t)sizeof(asi_agx_vm_bind_t), 3ULL) == ASI_AGX_OK);
        CHECK(m4_leaves[0].native_table_pa >= 0x10000000000ULL);
        uint64_t resolved_pa = 0ULL;
        CHECK(agx_uat_leaf_resolve_va(&m4_leaves[0], 0x200000000ULL, &resolved_pa, NULL));
        CHECK(resolved_pa >= 0x10000000000ULL);

        /* Verify T8132 ascwrap-v6 doorbell rings live Mac16,13 GFX-ASC 0x302608800/0x302608808 */
        const uint32_t pre_w64 = m4_mock.write64_count;
        uint64_t db_addr = 0ULL;
        CHECK(agx_fw_ring_doorbell(m4_fw, AGX_FW_CHAN_3D, AGX_ASC_EP_DOORBELL,
                                   0xCAFEBABE1234ULL, &db_addr) == AGX_FW_OK);
        CHECK(db_addr == 0x302608808ULL);
        CHECK(m4_mock.write64_count == pre_w64 + 2u);
        CHECK(m4_mock.last_addrs[pre_w64 % 32u] == 0x302608800ULL);
        CHECK(m4_mock.last_addrs[(pre_w64 + 1u) % 32u] == 0x302608808ULL);
        CHECK(m4_mock.last_vals[pre_w64 % 32u] == 0xCAFEBABE1234ULL);
        CHECK(m4_mock.last_vals[(pre_w64 + 1u) % 32u] == (uint64_t)AGX_ASC_EP_DOORBELL);

        agx_drm_bridge_shutdown(m4_bridge);
        free(m4_pkt);
        free(m4_bridge);
        free(m4_leaves);
        free(m4_ctx);
        free(m4_fw);
    }

    printf("[MULTI-DISPLAY M8d] 4-child VidPn, HPD connect/disconnect, ProMotion/HDR & DCP audio hooks verified OK\n");
    ++g_tests_passed;
}

int main(void) {
    test_fw_queues_and_doorbell();
    test_tdr_hang_recovery();
    test_directflip_and_promotion_vrr();
    test_shader_abi_and_pso_keys();
    test_pipelined_multiqueue_batching_and_tvb();
    test_wddm_vsync_multi_engine_mpo_power_and_tdr();
    test_brightness_vsync_timer_and_present_moves();
    test_dwm_shaders_and_d3d12_umd_pipeline();
    test_asahi_drm_bridge_and_ext_dp_target();
    test_security_fuzzing_and_boundary_hardening();
    test_multichild_vidpn_hpd_promotion_hdr_and_audio();

    printf("ALL %u APPLE-AGX PHASE 3.5+ (3D QUEUE/BATCH/TVB/TDR/DIRECTFLIP/VSYNC/BRIGHTNESS/WDDM/DWM-SHADERS/D3D12-UMD/ASAHI-DRM/EXT-DP/MULTI-DISPLAY-M8d/SECURITY) TEST SUITES PASSED (0 errors)\n",
           g_tests_passed);
    return 0;
}

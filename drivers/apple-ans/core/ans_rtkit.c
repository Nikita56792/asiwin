/* SPDX-License-Identifier: MIT */
/*
 * ans_rtkit.c - Apple ASC mailbox transport & RTKit v11/v12 boot/runtime protocol.
 */

#include "ans_rtkit.h"

#define RTKIT_ALIGN_16K            16384ULL
#define RTKIT_SEND_TIMEOUT_US      50000u
#define RTKIT_POLL_STEP_US         10u

/* ==========================================================================
 * ASC CPU Control & Mailbox Transport
 * ========================================================================== */

void ans_asc_cpu_start(const ans_mmio_ops_t *ops, void *ctx)
{
    uint32_t val = ops->read32(ctx, ANS_BANK_ASC, ANS_ASC_CPU_CONTROL);
    ops->write32(ctx, ANS_BANK_ASC, ANS_ASC_CPU_CONTROL, val | ANS_ASC_CPU_CONTROL_START);
    ops->barrier(ctx);
}

void ans_asc_cpu_stop(const ans_mmio_ops_t *ops, void *ctx)
{
    uint32_t val = ops->read32(ctx, ANS_BANK_ASC, ANS_ASC_CPU_CONTROL);
    ops->write32(ctx, ANS_BANK_ASC, ANS_ASC_CPU_CONTROL, val & ~ANS_ASC_CPU_CONTROL_START);
    ops->barrier(ctx);
}

bool ans_asc_cpu_running(const ans_mmio_ops_t *ops, void *ctx)
{
    return (ops->read32(ctx, ANS_BANK_ASC, ANS_ASC_CPU_CONTROL) & ANS_ASC_CPU_CONTROL_START) != 0;
}

bool ans_asc_can_send(const ans_mmio_ops_t *ops, void *ctx)
{
    return (ops->read32(ctx, ANS_BANK_MBOX, ANS_ASC_MBOX_A2I_CONTROL) &
            ANS_ASC_MBOX_CONTROL_FULL) == 0;
}

bool ans_asc_can_recv(const ans_mmio_ops_t *ops, void *ctx)
{
    return (ops->read32(ctx, ANS_BANK_MBOX, ANS_ASC_MBOX_I2A_CONTROL) &
            ANS_ASC_MBOX_CONTROL_EMPTY) == 0;
}

bool ans_asc_send(const ans_mmio_ops_t *ops, void *ctx, const ans_asc_msg_t *msg,
                  uint32_t timeout_us)
{
    if (!ans_mmio_ops_valid(ops) || !msg) {
        return false;
    }

    uint32_t waited = 0;
    while (!ans_asc_can_send(ops, ctx)) {
        if (waited >= timeout_us) {
            return false;
        }
        uint32_t step = (timeout_us - waited < RTKIT_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : RTKIT_POLL_STEP_US;
        if (step == 0) {
            step = 1u;
        }
        ops->stall_us(ctx, step);
        waited += step;
    }

    ops->barrier(ctx);
    ops->write64(ctx, ANS_BANK_MBOX, ANS_ASC_MBOX_A2I_SEND0, msg->msg0);
    ops->write64(ctx, ANS_BANK_MBOX, ANS_ASC_MBOX_A2I_SEND1, (uint64_t)msg->msg1);
    return true;
}

bool ans_asc_recv(const ans_mmio_ops_t *ops, void *ctx, ans_asc_msg_t *msg)
{
    if (!ans_mmio_ops_valid(ops) || !msg) {
        return false;
    }
    if (!ans_asc_can_recv(ops, ctx)) {
        return false;
    }

    msg->msg0 = ops->read64(ctx, ANS_BANK_MBOX, ANS_ASC_MBOX_I2A_RECV0);
    msg->msg1 = (uint32_t)ops->read64(ctx, ANS_BANK_MBOX, ANS_ASC_MBOX_I2A_RECV1);
    ops->barrier(ctx);
    return true;
}

bool ans_asc_recv_timeout(const ans_mmio_ops_t *ops, void *ctx, ans_asc_msg_t *msg,
                          uint32_t timeout_us)
{
    if (!ans_mmio_ops_valid(ops) || !msg) {
        return false;
    }

    uint32_t waited = 0;
    for (;;) {
        if (ans_asc_recv(ops, ctx, msg)) {
            return true;
        }
        if (waited >= timeout_us) {
            return false;
        }
        uint32_t step = (timeout_us - waited < RTKIT_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : RTKIT_POLL_STEP_US;
        if (step == 0) {
            step = 1u;
        }
        ops->stall_us(ctx, step);
        waited += step;
    }
}

/* ==========================================================================
 * RTKit Internal Helpers
 * ========================================================================== */

static bool rtk_send_timeout(ans_rtkit_t *rtk, uint8_t ep, uint64_t msg0,
                             uint32_t timeout_us, bool defer_on_full)
{
    ans_asc_msg_t m;
    m.msg0 = msg0;
    m.msg1 = (uint32_t)ep;
    if (!ans_asc_send(rtk->ops, rtk->ctx, &m, timeout_us)) {
        if (defer_on_full && timeout_us == 0u && !rtk->has_pending_tx) {
            rtk->pending_tx = m;
            rtk->has_pending_tx = true;
        }
        return false;
    }
    rtk->stats.tx_messages++;
    return true;
}

static bool rtk_send(ans_rtkit_t *rtk, uint8_t ep, uint64_t msg0)
{
    return rtk_send_timeout(rtk, ep, msg0, RTKIT_SEND_TIMEOUT_US, false);
}

static bool rtk_start_ep(ans_rtkit_t *rtk, uint8_t ep)
{
    uint64_t msg0 = ans_rtkit_pack_type(ANS_RTKIT_MGMT_START_EP) |
                    ANS_RTKIT_START_EP_FLAG_BIT |
                    ((uint64_t)ep << ANS_RTKIT_START_EP_IDX_SHIFT);
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, msg0)) {
        return false;
    }
    if (ep < 32u) {
        rtk->started_ep_mask |= (1u << ep);
    }
    return true;
}

static void rtk_free_buf(ans_rtkit_t *rtk, ans_rtkit_buf_t *buf)
{
    if (!buf) {
        return;
    }
    if (buf->sart_mapped && rtk->sart) {
        (void)ans_sart_remove_allowed(rtk->sart, buf->pa, buf->size);
    }
    if (buf->driver_owned && rtk->alloc_ops && rtk->alloc_ops->free_dma && buf->va) {
        rtk->alloc_ops->free_dma(rtk->alloc_ctx, buf->va, buf->pa, buf->size);
    }
    ans_memzero(buf, sizeof(*buf));
}

static ans_rtkit_status_t rtk_handle_buffer_request(ans_rtkit_t *rtk, uint8_t ep,
                                                    uint64_t msg, ans_rtkit_buf_t *buf,
                                                    uint32_t send_timeout_us)
{
    rtk->stats.buffer_requests++;

    uint64_t pages = (msg >> ANS_RTKIT_BUF_SIZE_SHIFT) & ANS_RTKIT_BUF_SIZE_MASK;
    uint64_t req_size = pages << 12;
    uint64_t iova = msg & ANS_RTKIT_BUF_IOVA_MASK;

    if (iova != 0) {
        /* Firmware already owns a pre-allocated buffer (no SART or alloc needed) */
        if (buf->driver_owned || buf->sart_mapped) {
            rtk_free_buf(rtk, buf);
        }
        buf->va = NULL;
        buf->pa = iova & ~rtk->dva_base;
        buf->dva = iova;
        buf->size = req_size;
        buf->driver_owned = false;
        buf->sart_mapped = false;
        return ANS_RTKIT_OK;
    }

    if (req_size == 0 || !rtk->alloc_ops || !rtk->alloc_ops->alloc_dma || !rtk->sart) {
        return ANS_RTKIT_NOMEM;
    }

    uint64_t aligned_size = (req_size + (RTKIT_ALIGN_16K - 1ULL)) & ~(RTKIT_ALIGN_16K - 1ULL);
    uint64_t pa = 0;
    void *va = rtk->alloc_ops->alloc_dma(rtk->alloc_ctx, aligned_size, &pa);
    if (!va || pa == 0 || (pa & ANS_SART_PAGE_MASK) != 0 ||
        ((pa | rtk->dva_base) & ~ANS_RTKIT_BUF_IOVA_MASK) != 0ULL) {
        if (va && rtk->alloc_ops->free_dma) {
            rtk->alloc_ops->free_dma(rtk->alloc_ctx, va, pa, aligned_size);
        }
        return ANS_RTKIT_NOMEM;
    }

    ans_memzero(va, (size_t)aligned_size);

    if (buf->driver_owned || buf->sart_mapped) {
        rtk_free_buf(rtk, buf);
    }

    if (!ans_sart_add_allowed(rtk->sart, pa, aligned_size)) {
        if (rtk->alloc_ops->free_dma) {
            rtk->alloc_ops->free_dma(rtk->alloc_ctx, va, pa, aligned_size);
        }
        return ANS_RTKIT_NOMEM;
    }

    buf->va = va;
    buf->pa = pa;
    buf->dva = pa;
    buf->size = aligned_size;
    buf->driver_owned = true;
    buf->sart_mapped = true;

    uint64_t reply = ans_rtkit_pack_type(ANS_RTKIT_MSG_BUFFER_REQUEST) |
                     ((pages & ANS_RTKIT_BUF_SIZE_MASK) << ANS_RTKIT_BUF_SIZE_SHIFT) |
                     ((buf->dva | rtk->dva_base) & ANS_RTKIT_BUF_IOVA_MASK);

    if (!rtk_send_timeout(rtk, ep, reply, send_timeout_us, false)) {
        rtk_free_buf(rtk, buf);
        return ANS_RTKIT_TIMEOUT;
    }

    return ANS_RTKIT_OK;
}

static void rtk_record_epmap_chunk(ans_rtkit_t *rtk, uint32_t base, uint32_t bitmap)
{
    if (base == 0u) {
        rtk->sys_ep_mask |= bitmap;
    }
}

static bool rtk_send_epmap_reply(ans_rtkit_t *rtk, uint32_t base, bool done,
                                 uint32_t send_timeout_us)
{
    uint64_t reply = ans_rtkit_pack_type(ANS_RTKIT_MGMT_EPMAP_REPLY) |
                     (((uint64_t)(base & ANS_RTKIT_EPMAP_BASE_MASK)) << ANS_RTKIT_EPMAP_BASE_SHIFT) |
                     (done ? ANS_RTKIT_EPMAP_DONE_BIT : ANS_RTKIT_EPMAP_MORE_BIT);
    return rtk_send_timeout(rtk, ANS_RTKIT_EP_MGMT, reply, send_timeout_us,
                            send_timeout_us == 0u);
}

static ans_rtkit_status_t rtk_dispatch_sys_msg(ans_rtkit_t *rtk, uint8_t ep, uint64_t msg,
                                               uint32_t send_timeout_us)
{
    uint32_t type = ans_rtkit_msg_type(msg);
    bool nonblocking = (send_timeout_us == 0u);

    switch (ep) {
    case ANS_RTKIT_EP_MGMT:
        switch (type) {
        case ANS_RTKIT_MGMT_IOP_PWR_ACK:
            rtk->iop_power = (uint32_t)(msg & ANS_RTKIT_PWR_MASK);
            rtk->stats.power_acks++;
            return ANS_RTKIT_OK;
        case ANS_RTKIT_MGMT_AP_PWR_ACK:
            rtk->ap_power = (uint32_t)(msg & ANS_RTKIT_PWR_MASK);
            rtk->stats.power_acks++;
            return ANS_RTKIT_OK;
        case ANS_RTKIT_MGMT_EPMAP: {
            uint32_t bitmap = (uint32_t)(msg & 0xffffffffu);
            uint32_t base = (uint32_t)((msg >> ANS_RTKIT_EPMAP_BASE_SHIFT) & ANS_RTKIT_EPMAP_BASE_MASK);
            bool done = (msg & ANS_RTKIT_EPMAP_DONE_BIT) != 0;
            rtk_record_epmap_chunk(rtk, base, bitmap);
            return rtk_send_epmap_reply(rtk, base, done, send_timeout_us)
                       ? ANS_RTKIT_OK
                       : ANS_RTKIT_TIMEOUT;
        }
        default:
            rtk->stats.unknown_messages++;
            return ANS_RTKIT_OK;
        }

    case ANS_RTKIT_EP_CRASHLOG:
        if (type == ANS_RTKIT_MSG_BUFFER_REQUEST) {
            if (rtk->state == ANS_RTKIT_STATE_BOOTED || rtk->crashlog.pa != 0 ||
                rtk->crashlog.dva != 0) {
                /* Post-boot or second crashlog buffer request signals IOP panic */
                rtk->crashed = true;
                rtk->state = ANS_RTKIT_STATE_CRASHED;
                return ANS_RTKIT_CRASHED;
            }
            return rtk_handle_buffer_request(rtk, ep, msg, &rtk->crashlog, send_timeout_us);
        }
        rtk->stats.unknown_messages++;
        return ANS_RTKIT_OK;

    case ANS_RTKIT_EP_SYSLOG:
        switch (type) {
        case ANS_RTKIT_MSG_BUFFER_REQUEST:
            return rtk_handle_buffer_request(rtk, ep, msg, &rtk->syslog, send_timeout_us);
        case ANS_RTKIT_MSG_SYSLOG_INIT:
            rtk->syslog_count = (uint32_t)(msg & 0xffffu);
            rtk->syslog_entry_size = (uint32_t)((msg >> 24) & 0xffffu);
            return ANS_RTKIT_OK;
        case ANS_RTKIT_MSG_SYSLOG_LOG:
            /* IOP blocks if syslog ring entries are not echoed back */
            if (!rtk_send_timeout(rtk, ep, msg, send_timeout_us, nonblocking)) {
                return ANS_RTKIT_TIMEOUT;
            }
            rtk->stats.syslog_acks++;
            return ANS_RTKIT_OK;
        default:
            rtk->stats.unknown_messages++;
            return ANS_RTKIT_OK;
        }

    case ANS_RTKIT_EP_IOREPORT:
        switch (type) {
        case ANS_RTKIT_MSG_BUFFER_REQUEST:
            return rtk_handle_buffer_request(rtk, ep, msg, &rtk->ioreport, send_timeout_us);
        case ANS_RTKIT_MSG_IOREPORT_ACK8:
        case ANS_RTKIT_MSG_IOREPORT_ACKC:
            if (!rtk_send_timeout(rtk, ep, msg, send_timeout_us, nonblocking)) {
                return ANS_RTKIT_TIMEOUT;
            }
            rtk->stats.ioreport_acks++;
            return ANS_RTKIT_OK;
        default:
            rtk->stats.unknown_messages++;
            return ANS_RTKIT_OK;
        }

    case ANS_RTKIT_EP_DEBUG:
        return ANS_RTKIT_OK;

    case ANS_RTKIT_EP_OSLOG: {
        uint32_t v12_type = (uint32_t)((msg >> ANS_RTKIT_OSLOG_V12_SHIFT) & ANS_RTKIT_TYPE_MASK);
        if (v12_type == ANS_RTKIT_MSG_OSLOG_INIT) {
            uint64_t ack = ((uint64_t)ANS_RTKIT_MSG_OSLOG_ACK) << ANS_RTKIT_OSLOG_V12_SHIFT;
            if (!rtk_send_timeout(rtk, ep, ack, send_timeout_us, nonblocking)) {
                return ANS_RTKIT_TIMEOUT;
            }
            return ANS_RTKIT_OK;
        }
        if (type == ANS_RTKIT_MSG_OSLOG_V11_INIT) {
            uint64_t ack = ans_rtkit_pack_type(ANS_RTKIT_MSG_OSLOG_V11_ACK);
            if (!rtk_send_timeout(rtk, ep, ack, send_timeout_us, nonblocking)) {
                return ANS_RTKIT_TIMEOUT;
            }
            return ANS_RTKIT_OK;
        }
        return ANS_RTKIT_OK;
    }

    default:
        rtk->stats.unknown_messages++;
        return ANS_RTKIT_OK;
    }
}

/* ==========================================================================
 * Public RTKit Lifecycle API
 * ========================================================================== */

bool ans_rtkit_init(ans_rtkit_t *rtk,
                    const ans_mmio_ops_t *ops, void *ctx,
                    ans_sart_t *sart,
                    const ans_rtkit_alloc_ops_t *alloc_ops, void *alloc_ctx,
                    uint64_t dva_base)
{
    if (!rtk || !ans_mmio_ops_valid(ops)) {
        return false;
    }

    ans_memzero(rtk, sizeof(*rtk));
    rtk->ops = ops;
    rtk->ctx = ctx;
    rtk->sart = sart;
    rtk->alloc_ops = alloc_ops;
    rtk->alloc_ctx = alloc_ctx;
    rtk->dva_base = dva_base;
    rtk->min_version = ANS_RTKIT_MIN_VERSION;
    rtk->max_version = ANS_RTKIT_MAX_VERSION;
    rtk->state = ANS_RTKIT_STATE_RESET;
    rtk->iop_power = ANS_RTKIT_PWR_OFF;
    rtk->ap_power = ANS_RTKIT_PWR_OFF;
    return true;
}

bool ans_rtkit_attach_running(ans_rtkit_t *rtk, const ans_mmio_ops_t *ops, void *ctx)
{
    if (!ans_rtkit_init(rtk, ops, ctx, NULL, NULL, NULL, 0ULL)) {
        return false;
    }
    rtk->state = ANS_RTKIT_STATE_BOOTED;
    rtk->iop_power = ANS_RTKIT_PWR_ON;
    rtk->ap_power = ANS_RTKIT_PWR_ON;
    return true;
}

static ans_rtkit_status_t rtk_service_internal(ans_rtkit_t *rtk, uint32_t budget,
                                               ans_asc_msg_t *app_msg_out,
                                               uint32_t send_timeout_us)
{
    if (!rtk || !ans_mmio_ops_valid(rtk->ops)) {
        return ANS_RTKIT_INVALID;
    }
    if (rtk->crashed) {
        return ANS_RTKIT_CRASHED;
    }

    if (rtk->has_pending_tx) {
        if (!ans_asc_send(rtk->ops, rtk->ctx, &rtk->pending_tx, send_timeout_us)) {
            return ANS_RTKIT_TIMEOUT;
        }
        rtk->has_pending_tx = false;
        rtk->stats.tx_messages++;
    }

    for (uint32_t i = 0; i < budget; i++) {
        ans_asc_msg_t raw;
        if (!ans_asc_recv(rtk->ops, rtk->ctx, &raw)) {
            return ANS_RTKIT_EMPTY;
        }
        rtk->stats.rx_messages++;

        if (raw.msg1 >= 0x100u) {
            rtk->stats.unknown_messages++;
            continue;
        }

        uint8_t ep = (uint8_t)raw.msg1;
        if (ep >= ANS_RTKIT_EP_APP_MIN) {
            if (app_msg_out) {
                *app_msg_out = raw;
            }
            return ANS_RTKIT_APP_MSG;
        }

        ans_rtkit_status_t st = rtk_dispatch_sys_msg(rtk, ep, raw.msg0, send_timeout_us);
        if (st != ANS_RTKIT_OK) {
            return st;
        }
    }

    return ANS_RTKIT_OK;
}

ans_rtkit_status_t ans_rtkit_service(ans_rtkit_t *rtk, uint32_t budget, ans_asc_msg_t *app_msg_out)
{
    return rtk_service_internal(rtk, budget, app_msg_out, RTKIT_SEND_TIMEOUT_US);
}

ans_rtkit_status_t ans_rtkit_service_noblock(ans_rtkit_t *rtk, uint32_t budget,
                                             ans_asc_msg_t *app_msg_out)
{
    return rtk_service_internal(rtk, budget, app_msg_out, 0u);
}

ans_rtkit_status_t ans_rtkit_boot(ans_rtkit_t *rtk, uint32_t timeout_us)
{
    if (!rtk || !ans_mmio_ops_valid(rtk->ops)) {
        return ANS_RTKIT_INVALID;
    }
    if (rtk->state == ANS_RTKIT_STATE_BOOTED) {
        return ANS_RTKIT_OK;
    }
    if (rtk->crashed) {
        return ANS_RTKIT_CRASHED;
    }

    /* Step 1: Start ASC CPU and wake IOP via IOP_PWR_STATE(INIT) */
    rtk->state = ANS_RTKIT_STATE_WAKING;
    ans_asc_cpu_start(rtk->ops, rtk->ctx);

    uint64_t wake_msg = ans_rtkit_pack_type(ANS_RTKIT_MGMT_IOP_PWR_STATE) |
                        (uint64_t)ANS_RTKIT_PWR_INIT;
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, wake_msg)) {
        return ANS_RTKIT_TIMEOUT;
    }

    /* Step 2: Receive HELLO and negotiate RTKit v11/v12 */
    ans_asc_msg_t raw;
    if (!ans_asc_recv_timeout(rtk->ops, rtk->ctx, &raw, timeout_us)) {
        return ANS_RTKIT_TIMEOUT;
    }
    rtk->stats.rx_messages++;

    if (raw.msg1 != ANS_RTKIT_EP_MGMT ||
        ans_rtkit_msg_type(raw.msg0) != ANS_RTKIT_MGMT_HELLO) {
        return ANS_RTKIT_PROTO_ERR;
    }

    uint32_t peer_min = (uint32_t)((raw.msg0 >> ANS_RTKIT_HELLO_MIN_SHIFT) & 0xffffu);
    uint32_t peer_max = (uint32_t)((raw.msg0 >> ANS_RTKIT_HELLO_MAX_SHIFT) & 0xffffu);

    if (peer_min > rtk->max_version || peer_max < rtk->min_version || peer_min > peer_max) {
        return ANS_RTKIT_UNSUPPORTED;
    }

    uint32_t want = (peer_max < rtk->max_version) ? peer_max : rtk->max_version;
    rtk->negotiated_version = want;

    uint64_t hello_ack = ans_rtkit_pack_type(ANS_RTKIT_MGMT_HELLO_ACK) |
                         ((uint64_t)want << ANS_RTKIT_HELLO_MIN_SHIFT) |
                         ((uint64_t)want << ANS_RTKIT_HELLO_MAX_SHIFT);
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, hello_ack)) {
        return ANS_RTKIT_TIMEOUT;
    }
    rtk->state = ANS_RTKIT_STATE_HELLO_DONE;

    /* Step 3: Receive and acknowledge all EPMAP chunks */
    bool epmap_done = false;
    uint32_t max_chunks = 16u;
    while (!epmap_done) {
        if (max_chunks-- == 0) {
            return ANS_RTKIT_PROTO_ERR;
        }
        if (!ans_asc_recv_timeout(rtk->ops, rtk->ctx, &raw, timeout_us)) {
            return ANS_RTKIT_TIMEOUT;
        }
        rtk->stats.rx_messages++;

        if (raw.msg1 != ANS_RTKIT_EP_MGMT ||
            ans_rtkit_msg_type(raw.msg0) != ANS_RTKIT_MGMT_EPMAP) {
            return ANS_RTKIT_PROTO_ERR;
        }

        uint32_t bitmap = (uint32_t)(raw.msg0 & 0xffffffffu);
        uint32_t base = (uint32_t)((raw.msg0 >> ANS_RTKIT_EPMAP_BASE_SHIFT) &
                                   ANS_RTKIT_EPMAP_BASE_MASK);
        epmap_done = (raw.msg0 & ANS_RTKIT_EPMAP_DONE_BIT) != 0;

        rtk_record_epmap_chunk(rtk, base, bitmap);
        if (!rtk_send_epmap_reply(rtk, base, epmap_done, RTKIT_SEND_TIMEOUT_US)) {
            return ANS_RTKIT_TIMEOUT;
        }
    }
    rtk->state = ANS_RTKIT_STATE_EPMAP_DONE;

    /* Step 4: Start advertised firmware system endpoints in m1n1 order */
    static const uint8_t start_order[] = {
        ANS_RTKIT_EP_DEBUG,
        ANS_RTKIT_EP_CRASHLOG,
        ANS_RTKIT_EP_SYSLOG,
        ANS_RTKIT_EP_IOREPORT,
        ANS_RTKIT_EP_OSLOG
    };
    for (size_t i = 0; i < sizeof(start_order); i++) {
        uint8_t ep = start_order[i];
        if ((rtk->sys_ep_mask & (1u << ep)) != 0) {
            if (!rtk_start_ep(rtk, ep)) {
                return ANS_RTKIT_TIMEOUT;
            }
        }
    }

    /* Step 5: Pump buffer requests and syslog until IOP reaches POWER_ON */
    uint32_t waited = 0;
    while (rtk->iop_power != ANS_RTKIT_PWR_ON) {
        ans_rtkit_status_t st = ans_rtkit_service(rtk, 16u, NULL);
        if (st < 0) {
            return st;
        }
        if (rtk->iop_power == ANS_RTKIT_PWR_ON) {
            break;
        }
        if (waited >= timeout_us) {
            return ANS_RTKIT_TIMEOUT;
        }
        uint32_t step = (timeout_us - waited < RTKIT_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : RTKIT_POLL_STEP_US;
        if (step == 0u) {
            step = 1u;
        }
        rtk->ops->stall_us(rtk->ctx, step);
        waited += step;
    }

    /* Step 6: Inform IOP that AP is ON (enables firmware logging) */
    uint64_t ap_on = ans_rtkit_pack_type(ANS_RTKIT_MGMT_AP_PWR_STATE) |
                     (uint64_t)ANS_RTKIT_PWR_ON;
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, ap_on)) {
        return ANS_RTKIT_TIMEOUT;
    }

    rtk->ap_power = ANS_RTKIT_PWR_ON;
    rtk->state = ANS_RTKIT_STATE_BOOTED;
    return ANS_RTKIT_OK;
}

static ans_rtkit_status_t rtk_power_down(ans_rtkit_t *rtk, uint32_t target_iop_pwr,
                                         ans_rtkit_boot_state_t target_state,
                                         uint32_t timeout_us)
{
    if (!rtk || !ans_mmio_ops_valid(rtk->ops)) {
        return ANS_RTKIT_INVALID;
    }
    if (rtk->crashed) {
        return ANS_RTKIT_CRASHED;
    }

    uint64_t ap_quiesce = ans_rtkit_pack_type(ANS_RTKIT_MGMT_AP_PWR_STATE) |
                          (uint64_t)ANS_RTKIT_PWR_QUIESCED;
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, ap_quiesce)) {
        return ANS_RTKIT_TIMEOUT;
    }

    uint32_t waited = 0;
    while (rtk->ap_power != ANS_RTKIT_PWR_QUIESCED) {
        ans_rtkit_status_t st = ans_rtkit_service(rtk, 16u, NULL);
        if (st < 0) {
            return st;
        }
        if (rtk->ap_power == ANS_RTKIT_PWR_QUIESCED) {
            break;
        }
        if (waited >= timeout_us) {
            return ANS_RTKIT_TIMEOUT;
        }
        uint32_t step = (timeout_us - waited < RTKIT_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : RTKIT_POLL_STEP_US;
        if (step == 0u) {
            step = 1u;
        }
        rtk->ops->stall_us(rtk->ctx, step);
        waited += step;
    }

    uint64_t iop_msg = ans_rtkit_pack_type(ANS_RTKIT_MGMT_IOP_PWR_STATE) |
                       (uint64_t)target_iop_pwr;
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, iop_msg)) {
        return ANS_RTKIT_TIMEOUT;
    }

    waited = 0;
    while (rtk->iop_power != target_iop_pwr) {
        ans_rtkit_status_t st = ans_rtkit_service(rtk, 16u, NULL);
        if (st < 0) {
            return st;
        }
        if (rtk->iop_power == target_iop_pwr) {
            break;
        }
        if (waited >= timeout_us) {
            return ANS_RTKIT_TIMEOUT;
        }
        uint32_t step = (timeout_us - waited < RTKIT_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : RTKIT_POLL_STEP_US;
        if (step == 0u) {
            step = 1u;
        }
        rtk->ops->stall_us(rtk->ctx, step);
        waited += step;
    }

    rtk->state = target_state;
    return ANS_RTKIT_OK;
}

ans_rtkit_status_t ans_rtkit_quiesce(ans_rtkit_t *rtk, uint32_t timeout_us)
{
    return rtk_power_down(rtk, ANS_RTKIT_PWR_QUIESCED, ANS_RTKIT_STATE_QUIESCED, timeout_us);
}

ans_rtkit_status_t ans_rtkit_sleep(ans_rtkit_t *rtk, uint32_t timeout_us)
{
    return rtk_power_down(rtk, ANS_RTKIT_PWR_SLEEP, ANS_RTKIT_STATE_SLEEPING, timeout_us);
}

ans_rtkit_status_t ans_rtkit_wake(ans_rtkit_t *rtk, uint32_t timeout_us)
{
    if (!rtk || !ans_mmio_ops_valid(rtk->ops)) {
        return ANS_RTKIT_INVALID;
    }
    if (rtk->crashed) {
        return ANS_RTKIT_CRASHED;
    }
    if (rtk->state == ANS_RTKIT_STATE_BOOTED) {
        return ANS_RTKIT_OK;
    }

    uint64_t iop_on = ans_rtkit_pack_type(ANS_RTKIT_MGMT_IOP_PWR_STATE) |
                      (uint64_t)ANS_RTKIT_PWR_ON;
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, iop_on)) {
        return ANS_RTKIT_TIMEOUT;
    }

    uint32_t waited = 0;
    while (rtk->iop_power != ANS_RTKIT_PWR_ON) {
        ans_rtkit_status_t st = ans_rtkit_service(rtk, 16u, NULL);
        if (st < 0) {
            return st;
        }
        if (rtk->iop_power == ANS_RTKIT_PWR_ON) {
            break;
        }
        if (waited >= timeout_us) {
            return ANS_RTKIT_TIMEOUT;
        }
        uint32_t step = (timeout_us - waited < RTKIT_POLL_STEP_US)
                            ? (timeout_us - waited)
                            : RTKIT_POLL_STEP_US;
        if (step == 0u) {
            step = 1u;
        }
        rtk->ops->stall_us(rtk->ctx, step);
        waited += step;
    }

    uint64_t ap_on = ans_rtkit_pack_type(ANS_RTKIT_MGMT_AP_PWR_STATE) |
                     (uint64_t)ANS_RTKIT_PWR_ON;
    if (!rtk_send(rtk, ANS_RTKIT_EP_MGMT, ap_on)) {
        return ANS_RTKIT_TIMEOUT;
    }

    rtk->ap_power = ANS_RTKIT_PWR_ON;
    rtk->state = ANS_RTKIT_STATE_BOOTED;
    return ANS_RTKIT_OK;
}

void ans_rtkit_teardown(ans_rtkit_t *rtk)
{
    if (!rtk) {
        return;
    }
    rtk_free_buf(rtk, &rtk->ioreport);
    rtk_free_buf(rtk, &rtk->syslog);
    rtk_free_buf(rtk, &rtk->crashlog);
    rtk->has_pending_tx = false;
    ans_memzero(&rtk->pending_tx, sizeof(rtk->pending_tx));
    rtk->state = ANS_RTKIT_STATE_RESET;
}

/* SPDX-License-Identifier: MIT */
/*
 * ans_rtkit.h - Apple ASC mailbox transport & RTKit v11/v12 IOP protocol.
 *
 * Implements both:
 *   1. Full cold-boot handshake (ASC CPU start, IOP_PWR_STATE(INIT), HELLO/v11-v12,
 *      EPMAP negotiation, system endpoint start, SART-backed buffer allocation for
 *      crashlog/syslog/ioreport, IOP_PWR_STATE_ACK(ON), AP_PWR_STATE(ON)).
 *   2. Adopted / post-boot runtime servicing (when m1n1 or UEFI already booted
 *      the IOP and handed the running controller over to Windows).
 *
 * Freestanding C11: zero Windows/libc dependencies.
 */

#ifndef APPLE_ANS_RTKIT_H_
#define APPLE_ANS_RTKIT_H_

#include "ans_sart.h"
#include "ans_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * ASC CPU Control & Mailbox Registers
 * ========================================================================== */

#define ANS_ASC_CPU_CONTROL           0x0044u
#define ANS_ASC_CPU_CONTROL_START     0x0010u

#define ANS_ASC_MAILBOX_OFFSET        0x8000u
#define ANS_ASC_MBOX_A2I_CONTROL      0x0110u
#define ANS_ASC_MBOX_I2A_CONTROL      0x0114u
#define ANS_ASC_MBOX_A2I_SEND0        0x0800u
#define ANS_ASC_MBOX_A2I_SEND1        0x0808u
#define ANS_ASC_MBOX_I2A_RECV0        0x0830u
#define ANS_ASC_MBOX_I2A_RECV1        0x0838u

#define ANS_ASC_MBOX_CONTROL_FULL     (1u << 16)
#define ANS_ASC_MBOX_CONTROL_EMPTY    (1u << 17)

/* ==========================================================================
 * RTKit Endpoints, Messages, Versions & Power States
 * ========================================================================== */

#define ANS_RTKIT_EP_MGMT             0x00u
#define ANS_RTKIT_EP_CRASHLOG         0x01u
#define ANS_RTKIT_EP_SYSLOG           0x02u
#define ANS_RTKIT_EP_DEBUG            0x03u
#define ANS_RTKIT_EP_IOREPORT         0x04u
#define ANS_RTKIT_EP_OSLOG            0x08u
#define ANS_RTKIT_EP_APP_MIN          0x20u

#define ANS_RTKIT_MIN_VERSION         11u
#define ANS_RTKIT_MAX_VERSION         12u

/* Management message types (bits [59:52]) */
#define ANS_RTKIT_MGMT_HELLO          0x01u
#define ANS_RTKIT_MGMT_HELLO_ACK      0x02u
#define ANS_RTKIT_MGMT_START_EP       0x05u
#define ANS_RTKIT_MGMT_IOP_PWR_STATE  0x06u
#define ANS_RTKIT_MGMT_IOP_PWR_ACK    0x07u
#define ANS_RTKIT_MGMT_EPMAP          0x08u
#define ANS_RTKIT_MGMT_EPMAP_REPLY    0x08u
#define ANS_RTKIT_MGMT_AP_PWR_STATE   0x0bu
#define ANS_RTKIT_MGMT_AP_PWR_ACK     0x0bu

/* System endpoint message types (bits [59:52]; v12 OSLOG uses bits [63:56]) */
#define ANS_RTKIT_MSG_BUFFER_REQUEST  0x01u
#define ANS_RTKIT_MSG_SYSLOG_LOG      0x05u
#define ANS_RTKIT_MSG_SYSLOG_INIT     0x08u
#define ANS_RTKIT_MSG_IOREPORT_ACK8   0x08u
#define ANS_RTKIT_MSG_IOREPORT_ACKC   0x0cu
#define ANS_RTKIT_OSLOG_V12_SHIFT     56u
#define ANS_RTKIT_MSG_OSLOG_INIT      0x10u /* v12: (msg >> 56) & 0xff == 0x10 */
#define ANS_RTKIT_MSG_OSLOG_ACK       0x30u /* v12: 0x30ULL << 56 */
#define ANS_RTKIT_MSG_OSLOG_V11_INIT  0x01u /* v11: (msg >> 52) & 0xff == 0x01 */
#define ANS_RTKIT_MSG_OSLOG_V11_ACK   0x02u /* v11: 0x02ULL << 52 */

/* RTKit power states */
#define ANS_RTKIT_PWR_OFF             0x0000u
#define ANS_RTKIT_PWR_SLEEP           0x0001u
#define ANS_RTKIT_PWR_QUIESCED        0x0010u
#define ANS_RTKIT_PWR_ON              0x0020u
#define ANS_RTKIT_PWR_INIT            0x0220u

/* Bit-field packing/unpacking helpers */
#define ANS_RTKIT_TYPE_SHIFT          52u
#define ANS_RTKIT_TYPE_MASK           0xffULL
#define ANS_RTKIT_PWR_MASK            0xffffULL
#define ANS_RTKIT_HELLO_MIN_SHIFT     0u
#define ANS_RTKIT_HELLO_MAX_SHIFT     16u
#define ANS_RTKIT_EPMAP_DONE_BIT      (1ULL << 51)
#define ANS_RTKIT_EPMAP_MORE_BIT      (1ULL << 0)
#define ANS_RTKIT_EPMAP_BASE_SHIFT    32u
#define ANS_RTKIT_EPMAP_BASE_MASK     0x7ULL
#define ANS_RTKIT_START_EP_IDX_SHIFT  32u
#define ANS_RTKIT_START_EP_FLAG_BIT   (1ULL << 1)
#define ANS_RTKIT_BUF_SIZE_SHIFT      44u
#define ANS_RTKIT_BUF_SIZE_MASK       0xffULL
#define ANS_RTKIT_BUF_IOVA_MASK       ((1ULL << 42) - 1ULL)

static inline uint32_t ans_rtkit_msg_type(uint64_t msg)
{
    return (uint32_t)((msg >> ANS_RTKIT_TYPE_SHIFT) & ANS_RTKIT_TYPE_MASK);
}

static inline uint64_t ans_rtkit_pack_type(uint32_t type)
{
    return ((uint64_t)(type & 0xffu)) << ANS_RTKIT_TYPE_SHIFT;
}

typedef enum ans_rtkit_status {
    ANS_RTKIT_OK          = 0,
    ANS_RTKIT_EMPTY       = 1,
    ANS_RTKIT_APP_MSG     = 2,
    ANS_RTKIT_INVALID     = -1,
    ANS_RTKIT_TIMEOUT     = -2,
    ANS_RTKIT_UNSUPPORTED = -3,
    ANS_RTKIT_NOMEM       = -4,
    ANS_RTKIT_PROTO_ERR   = -5,
    ANS_RTKIT_CRASHED     = -6
} ans_rtkit_status_t;

typedef enum ans_rtkit_boot_state {
    ANS_RTKIT_STATE_RESET      = 0,
    ANS_RTKIT_STATE_WAKING     = 1,
    ANS_RTKIT_STATE_HELLO_DONE = 2,
    ANS_RTKIT_STATE_EPMAP_DONE = 3,
    ANS_RTKIT_STATE_BOOTED     = 4,
    ANS_RTKIT_STATE_QUIESCED   = 5,
    ANS_RTKIT_STATE_SLEEPING   = 6,
    ANS_RTKIT_STATE_CRASHED    = 7
} ans_rtkit_boot_state_t;

typedef struct ans_asc_msg {
    uint64_t msg0;
    uint32_t msg1;
} ans_asc_msg_t;

typedef struct ans_rtkit_buf {
    void    *va;
    uint64_t pa;
    uint64_t dva;
    uint64_t size;
    bool     driver_owned;
    bool     sart_mapped;
} ans_rtkit_buf_t;

typedef struct ans_rtkit_alloc_ops {
    /* Allocate 16 KiB-aligned zeroed DMA memory, returning host PA via *pa_out */
    void *(*alloc_dma)(void *ctx, uint64_t size, uint64_t *pa_out);
    void (*free_dma)(void *ctx, void *va, uint64_t pa, uint64_t size);
} ans_rtkit_alloc_ops_t;

typedef struct ans_rtkit_stats {
    uint64_t rx_messages;
    uint64_t tx_messages;
    uint64_t syslog_acks;
    uint64_t ioreport_acks;
    uint64_t power_acks;
    uint64_t buffer_requests;
    uint64_t unknown_messages;
} ans_rtkit_stats_t;

typedef struct ans_rtkit {
    const ans_mmio_ops_t        *ops;
    void                        *ctx;
    ans_sart_t                  *sart;       /* Optional when attached post-boot */
    const ans_rtkit_alloc_ops_t *alloc_ops;  /* Required for cold-boot buffer requests */
    void                        *alloc_ctx;

    uint64_t                     dva_base;   /* From ADT asc-dram-mask (often 0) */
    uint32_t                     min_version;
    uint32_t                     max_version;
    uint32_t                     negotiated_version;

    ans_rtkit_boot_state_t       state;
    uint32_t                     iop_power;
    uint32_t                     ap_power;
    uint32_t                     sys_ep_mask; /* Advertised system endpoints [0..31] */
    uint32_t                     started_ep_mask;

    ans_rtkit_buf_t              crashlog;
    ans_rtkit_buf_t              syslog;
    ans_rtkit_buf_t              ioreport;

    uint32_t                     syslog_count;
    uint32_t                     syslog_entry_size;

    ans_rtkit_stats_t            stats;
    ans_asc_msg_t                pending_tx;
    bool                         has_pending_tx;
    bool                         crashed;
} ans_rtkit_t;

/* Low-level ASC mailbox operations */
void ans_asc_cpu_start(const ans_mmio_ops_t *ops, void *ctx);
void ans_asc_cpu_stop(const ans_mmio_ops_t *ops, void *ctx);
bool ans_asc_cpu_running(const ans_mmio_ops_t *ops, void *ctx);
bool ans_asc_can_send(const ans_mmio_ops_t *ops, void *ctx);
bool ans_asc_can_recv(const ans_mmio_ops_t *ops, void *ctx);
bool ans_asc_send(const ans_mmio_ops_t *ops, void *ctx, const ans_asc_msg_t *msg,
                  uint32_t timeout_us);
bool ans_asc_recv(const ans_mmio_ops_t *ops, void *ctx, ans_asc_msg_t *msg);
bool ans_asc_recv_timeout(const ans_mmio_ops_t *ops, void *ctx, ans_asc_msg_t *msg,
                          uint32_t timeout_us);

/* RTKit lifecycle */
bool ans_rtkit_init(ans_rtkit_t *rtk,
                    const ans_mmio_ops_t *ops, void *ctx,
                    ans_sart_t *sart,
                    const ans_rtkit_alloc_ops_t *alloc_ops, void *alloc_ctx,
                    uint64_t dva_base);

/* Attach to an IOP already booted by m1n1/UEFI (post-boot mailbox servicing only) */
bool ans_rtkit_attach_running(ans_rtkit_t *rtk, const ans_mmio_ops_t *ops, void *ctx);

/* Execute full RTKit v11/v12 boot handshake */
ans_rtkit_status_t ans_rtkit_boot(ans_rtkit_t *rtk, uint32_t timeout_us);

/* Process up to `budget` pending I2A mailbox messages; returns APP_MSG if ep >= 0x20 */
ans_rtkit_status_t ans_rtkit_service(ans_rtkit_t *rtk, uint32_t budget, ans_asc_msg_t *app_msg_out);

/* Non-blocking runtime servicing for ISR/DIRQL paths (send timeout_us = 0; never stalls) */
ans_rtkit_status_t ans_rtkit_service_noblock(ans_rtkit_t *rtk, uint32_t budget,
                                             ans_asc_msg_t *app_msg_out);

/* Clean power-down / wake transitions & buffer cleanup */
ans_rtkit_status_t ans_rtkit_quiesce(ans_rtkit_t *rtk, uint32_t timeout_us);
ans_rtkit_status_t ans_rtkit_sleep(ans_rtkit_t *rtk, uint32_t timeout_us);
ans_rtkit_status_t ans_rtkit_wake(ans_rtkit_t *rtk, uint32_t timeout_us);
void ans_rtkit_teardown(ans_rtkit_t *rtk);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANS_RTKIT_H_ */

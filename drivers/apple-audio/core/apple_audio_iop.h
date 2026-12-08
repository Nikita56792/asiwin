/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon M4 `iop-audio-controller` RTKit/IPC Client & HDMI/DP Audio ELD
 *
 * Pure freestanding C11 (zero libc, zero Windows headers, zero FPU/NEON ops).
 *
 * Clean-room RTKit v12 mailbox + shared-ring IPC protocol for M4-family
 * (`T8132` Donan, `T6040` Brava Chop, `T6041` Brava) `iop-audio-controller`:
 *   - RTKit management handshake (HELLO/HELLO_ACK, endpoint map, power state)
 *   - System endpoint servicing (CRASHLOG fail-closed, SYSLOG/IOREPORT/OSLOG)
 *   - Audio endpoint (0x20) + 64-byte shared-ring command/completion IPC:
 *       open_stream -> set_format(48/96 kHz, S24/S32) -> register_dma(16KiB) ->
 *       start -> position/frame tracking -> stop -> close_stream
 *
 * HARDWARE-PENDING NOTE (Class B — Live Silicon Verification):
 *   Exact M4 `iop-audio-controller` endpoint 0x20 message sub-opcodes and
 *   shared-ring descriptor field offsets are clean-room modelled on Apple
 *   ASC/RTKit v12 IPC conventions and require live M4 endpoint trace
 *   verification (`Mac16,5` / `T8132` / `T6040`) before enabling un-gated audio.
 */

#ifndef APPLE_AUDIO_IOP_H_
#define APPLE_AUDIO_IOP_H_

#include "apple_audio_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Apple ASC v6 / RTKit v12 Mailbox Registers & System Endpoints
 * ========================================================================== */
#define APPLE_AUDIO_ASC_A2I_CTRL       0x0110U
#define APPLE_AUDIO_ASC_I2A_CTRL       0x0114U
#define APPLE_AUDIO_ASC_CTRL_FULL      (1U << 16)
#define APPLE_AUDIO_ASC_CTRL_EMPTY     (1U << 17)
#define APPLE_AUDIO_ASC_A2I_SEND0      0x0800U
#define APPLE_AUDIO_ASC_A2I_SEND1      0x0804U
#define APPLE_AUDIO_ASC_I2A_RECV0      0x0830U
#define APPLE_AUDIO_ASC_I2A_RECV1      0x0834U

#define APPLE_IOP_RTKIT_EP_MGMT        0x00U
#define APPLE_IOP_RTKIT_EP_CRASHLOG    0x01U
#define APPLE_IOP_RTKIT_EP_SYSLOG      0x02U
#define APPLE_IOP_RTKIT_EP_DEBUG       0x03U
#define APPLE_IOP_RTKIT_EP_IOREPORT    0x04U
#define APPLE_IOP_RTKIT_EP_OSLOG       0x08U
#define APPLE_IOP_RTKIT_EP_AUDIO       0x20U

/* RTKit Management Message Types (bits [59:52]) */
#define APPLE_IOP_MGMT_TYPE_SHIFT      52U
#define APPLE_IOP_MGMT_TYPE_MASK       0xFFULL
#define APPLE_IOP_MGMT_HELLO           0x01U
#define APPLE_IOP_MGMT_HELLO_ACK       0x02U
#define APPLE_IOP_MGMT_PING            0x03U
#define APPLE_IOP_MGMT_PING_ACK        0x04U
#define APPLE_IOP_MGMT_EPMAP           0x05U
#define APPLE_IOP_MGMT_EPMAP_ACK       0x06U
#define APPLE_IOP_MGMT_SET_IOP_PWR     0x07U
#define APPLE_IOP_MGMT_IOP_PWR_ACK     0x08U
#define APPLE_IOP_MGMT_START_EP        0x05U /* Sub-op in MGMT payload when EPMAP complete */
#define APPLE_IOP_MGMT_SET_AP_PWR      0x0BU

#define APPLE_IOP_PWR_STATE_OFF        0x000U
#define APPLE_IOP_PWR_STATE_SLEEP      0x020U
#define APPLE_IOP_PWR_STATE_ON         0x220U

#define APPLE_IOP_RTKIT_MIN_VER        11U
#define APPLE_IOP_RTKIT_MAX_VER        12U

/* System endpoint message types */
#define APPLE_IOP_SYS_BUF_REQ          0x01U
#define APPLE_IOP_SYS_SYSLOG_LOG       0x05U
#define APPLE_IOP_SYS_IOREPORT_ACK8    0x08U
#define APPLE_IOP_SYS_IOREPORT_ACKC    0x0CU
#define APPLE_IOP_SYS_OSLOG_INIT       0x01U
#define APPLE_IOP_SYS_OSLOG_ACK        0x02U
#define APPLE_IOP_OSLOG_TYPE_SHIFT     56U
#define APPLE_IOP_OSLOG_INIT_V12       0x10U
#define APPLE_IOP_OSLOG_ACK_V12        0x30U

/* Audio Endpoint (0x20) Mailbox Opcodes (bits [7:0] of 64-bit msg) */
#define APPLE_IOP_AUD_OP_MASK          0xFFULL
#define APPLE_IOP_AUD_SEQ_SHIFT        8U
#define APPLE_IOP_AUD_SEQ_MASK         0xFFULL
#define APPLE_IOP_AUD_STREAM_SHIFT     16U
#define APPLE_IOP_AUD_STREAM_MASK      0x0FULL
#define APPLE_IOP_AUD_ARG_SHIFT        24U

#define APPLE_IOP_CMD_RING_INIT        0x01U /* Register shared IPC ring IOVA */
#define APPLE_IOP_CMD_OPEN_STREAM      0x10U
#define APPLE_IOP_CMD_CLOSE_STREAM     0x11U
#define APPLE_IOP_CMD_SET_FORMAT       0x12U
#define APPLE_IOP_CMD_REG_DMA_BUF      0x13U
#define APPLE_IOP_CMD_START_STREAM     0x14U
#define APPLE_IOP_CMD_STOP_STREAM      0x15U
#define APPLE_IOP_CMD_GET_POS          0x16U
#define APPLE_IOP_EVT_POS_UPDATE       0x20U
#define APPLE_IOP_EVT_XRUN             0x21U

/* Shared IPC Ring Geometry */
#define APPLE_IOP_IPC_RING_DEPTH       16U
#define APPLE_IOP_MAX_STREAMS          4U

#define APPLE_IOP_STREAM_SPK_TX        0U
#define APPLE_IOP_STREAM_HP_TX         1U
#define APPLE_IOP_STREAM_HS_RX         2U
#define APPLE_IOP_STREAM_DMIC_RX       3U

typedef enum {
    APPLE_IOP_DIR_TX = 0,
    APPLE_IOP_DIR_RX = 1
} apple_iop_dir_t;

typedef enum {
    APPLE_IOP_STREAM_CLOSED     = 0,
    APPLE_IOP_STREAM_OPEN       = 1,
    APPLE_IOP_STREAM_CONFIGURED = 2,
    APPLE_IOP_STREAM_DMA_BOUND  = 3,
    APPLE_IOP_STREAM_RUNNING    = 4,
    APPLE_IOP_STREAM_STOPPED    = 5
} apple_iop_stream_state_t;

/* 64-byte Shared-Memory IPC Command/Completion Descriptor */
typedef struct {
    uint32_t opcode;
    uint32_t seq_id;
    uint32_t stream_id;
    uint32_t dir;
    uint32_t sample_rate_hz;
    uint32_t bits_per_sample;
    uint32_t channels;
    uint32_t slot_mask;
    uint64_t dma_iova;
    uint32_t dma_bytes;
    uint32_t period_bytes;
    uint64_t hw_frames;
    uint32_t hw_ring_off;
    int32_t  status;
} apple_iop_ipc_desc_t;

/* Shared-memory IPC ring shared between AP and M4 iop-audio-controller */
typedef struct {
    uint32_t             magic;      /* 0x41494F50 'AIOP' */
    uint32_t             version;    /* 1 */
    uint32_t             tx_prod;    /* AP-written command producer index */
    uint32_t             tx_cons;    /* IOP-updated command consumer index */
    uint32_t             rx_prod;    /* IOP-written completion/event producer index */
    uint32_t             rx_cons;    /* AP-updated completion consumer index */
    apple_iop_ipc_desc_t cmd[APPLE_IOP_IPC_RING_DEPTH];
    apple_iop_ipc_desc_t rsp[APPLE_IOP_IPC_RING_DEPTH];
} apple_iop_ipc_ring_t;

#define APPLE_IOP_IPC_RING_MAGIC 0x41494F50U /* 'AIOP' */

/* Abstracted RTKit Mailbox Transport Ops (works with ASC MMIO or mock/EL2) */
typedef struct {
    void *ctx;
    int  (*send_msg)(void *ctx, uint8_t ep, uint64_t msg);
    int  (*recv_msg)(void *ctx, uint8_t *ep_out, uint64_t *msg_out);
    void (*udelay)(void *ctx, uint32_t us);
} apple_iop_mbox_ops_t;

typedef struct {
    uint32_t                 stream_id;
    apple_iop_dir_t          dir;
    apple_iop_stream_state_t state;
    uint32_t                 sample_rate_hz;
    uint32_t                 bits_per_sample;
    uint32_t                 channels;
    uint32_t                 slot_mask;
    uint64_t                 dma_iova;
    uint32_t                 dma_bytes;
    uint32_t                 period_bytes;
    uint64_t                 frames_transferred;
    uint64_t                 total_bytes_transferred;
    uint32_t                 hw_ring_offset;
    uint32_t                 xrun_count;
} apple_iop_stream_t;

typedef struct {
    apple_audio_soc_t    soc;
    apple_iop_mbox_ops_t mbox;
    apple_iop_ipc_ring_t *shared_ring;
    uint64_t             shared_ring_iova;
    apple_iop_ipc_ring_t local_ring_storage; /* Fallback ring if no shmem PA provided */

    bool                 initialized;
    bool                 rtkit_booted;
    bool                 audio_ep_ready;
    bool                 rtkit_crashed;
    bool                 hw_trace_pending; /* True until live M4 trace validates opcodes */
    uint32_t             rtkit_version;
    uint32_t             iop_power_state;
    uint32_t             next_seq_id;
    uint32_t             rtkit_sys_acks;
    uint64_t             ep_bitmap;

    apple_iop_stream_t   streams[APPLE_IOP_MAX_STREAMS];
} apple_audio_iop_t;

/* Built-in Apple ASC v6 MMIO mailbox transport helper context */
typedef struct {
    apple_mmio_ops_t mmio;
    void            (*delay_us)(void *ctx, uint32_t us);
    void            *delay_ctx;
} apple_iop_asc_mmio_ctx_t;

/* Create apple_iop_mbox_ops_t backed by real ASC MMIO registers (+0x110..0x834) */
apple_aud_status_t apple_audio_iop_bind_asc_mmio(apple_iop_asc_mmio_ctx_t *asc_ctx,
                                                 const apple_mmio_ops_t *mmio,
                                                 void (*delay_us)(void *ctx, uint32_t us),
                                                 void *delay_ctx,
                                                 apple_iop_mbox_ops_t *ops_out);

/* Initialize IOP audio client & execute RTKit v12 handshake + shared-ring registration */
apple_aud_status_t apple_audio_iop_init(apple_audio_iop_t *iop,
                                        apple_audio_soc_t soc,
                                        const apple_iop_mbox_ops_t *mbox,
                                        apple_iop_ipc_ring_t *shared_ring,
                                        uint64_t shared_ring_iova);

/* Stream lifecycle IPC operations */
apple_aud_status_t apple_audio_iop_open_stream(apple_audio_iop_t *iop,
                                               uint32_t stream_id,
                                               apple_iop_dir_t dir);

apple_aud_status_t apple_audio_iop_set_format(apple_audio_iop_t *iop,
                                              uint32_t stream_id,
                                              uint32_t sample_rate_hz,
                                              uint32_t bits_per_sample,
                                              uint32_t channels,
                                              uint32_t slot_mask);

apple_aud_status_t apple_audio_iop_register_dma(apple_audio_iop_t *iop,
                                                uint32_t stream_id,
                                                uint64_t dma_iova,
                                                uint32_t dma_bytes,
                                                uint32_t period_bytes);

apple_aud_status_t apple_audio_iop_start_stream(apple_audio_iop_t *iop,
                                                uint32_t stream_id);

apple_aud_status_t apple_audio_iop_stop_stream(apple_audio_iop_t *iop,
                                               uint32_t stream_id);

apple_aud_status_t apple_audio_iop_close_stream(apple_audio_iop_t *iop,
                                                uint32_t stream_id);

/* Poll RTKit mailbox + shared completion ring for position updates / xruns */
apple_aud_status_t apple_audio_iop_poll_events(apple_audio_iop_t *iop);

/* Query tracked stream position (optionally refreshes via GET_POS IPC) */
apple_aud_status_t apple_audio_iop_get_position(apple_audio_iop_t *iop,
                                                uint32_t stream_id,
                                                bool query_hw,
                                                uint64_t *frames_out,
                                                uint64_t *bytes_out,
                                                uint32_t *ring_off_out);

/* Cleanly stop & close all active streams and power down IOP */
apple_aud_status_t apple_audio_iop_shutdown(apple_audio_iop_t *iop);

/* ==========================================================================
 * HDMI / DisplayPort Audio Endpoint ELD & CEA-861 InfoFrame Plumbing
 * (Pairs with Milestone M8d DCP / dcpext0 Audio InfoFrame Transmission)
 * ========================================================================== */
#define APPLE_HDMI_MAX_ELD_BYTES      128U
#define APPLE_HDMI_AUDIO_INFOFRAME_SZ 14U  /* 4B CEA-861 header + 10B payload */

#define APPLE_HDMI_RATE_48KHZ         (1U << 0)
#define APPLE_HDMI_RATE_96KHZ         (1U << 1)
#define APPLE_HDMI_RATE_192KHZ        (1U << 2)

#define APPLE_HDMI_FMT_LPCM_16        (1U << 0)
#define APPLE_HDMI_FMT_LPCM_24        (1U << 1)

typedef struct {
    bool     connected;
    uint32_t port_index;
    uint32_t max_channels;
    uint32_t sample_rate_mask;
    uint32_t format_mask;
    uint32_t active_sample_rate_hz;
    uint32_t active_channels;
    uint32_t active_bits_per_sample;
    uint8_t  eld_len;
    uint8_t  eld_bytes[APPLE_HDMI_MAX_ELD_BYTES];
    uint8_t  cea_sad[3];
    uint8_t  audio_infoframe[APPLE_HDMI_AUDIO_INFOFRAME_SZ];
    char     monitor_name[16];
    uint32_t jack_change_count;
} apple_hdmi_audio_state_t;

void apple_hdmi_audio_init(apple_hdmi_audio_state_t *hdmi);

/* Update HDMI/DP sink presence + parse HDA/CEA ELD + rebuild CEA-861 Audio InfoFrame.
 * Sets *changed_out = true if connection or audio capabilities changed. */
apple_aud_status_t apple_hdmi_audio_update_eld(apple_hdmi_audio_state_t *hdmi,
                                               uint32_t port_index,
                                               bool connected,
                                               const uint8_t *eld,
                                               uint32_t eld_len,
                                               bool *changed_out);

/* Rebuild CEA-861 Audio InfoFrame for active stream parameters (e.g. 48 kHz 2ch/6ch/8ch) */
apple_aud_status_t apple_hdmi_audio_build_infoframe(apple_hdmi_audio_state_t *hdmi,
                                                    uint32_t sample_rate_hz,
                                                    uint32_t channels,
                                                    uint32_t bits_per_sample);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AUDIO_IOP_H_ */

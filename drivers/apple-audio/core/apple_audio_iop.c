/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon M4 `iop-audio-controller` RTKit/IPC Client & HDMI/DP Audio ELD
 *
 * Pure freestanding C11 (zero libc, zero FPU).
 */

#include "apple_audio_iop.h"

#define IOP_POLL_LIMIT 128U

/* ==========================================================================
 * Apple ASC v6 MMIO Mailbox Adapter
 * ========================================================================== */

static int iop_asc_mmio_send(void *ctx, uint8_t ep, uint64_t msg) {
    apple_iop_asc_mmio_ctx_t *asc = (apple_iop_asc_mmio_ctx_t *)ctx;
    if (!asc || !asc->mmio.read32 || !asc->mmio.write32) {
        return -1;
    }

    for (uint32_t spin = 0U; spin < 256U; ++spin) {
        uint32_t ctrl = asc->mmio.read32(asc->mmio.ctx, APPLE_AUDIO_ASC_A2I_CTRL);
        if ((ctrl & APPLE_AUDIO_ASC_CTRL_FULL) == 0U) {
            break;
        }
        if (asc->delay_us) {
            asc->delay_us(asc->delay_ctx, 10U);
        }
        if (spin == 255U) {
            return -1;
        }
    }

    uint32_t msg_lo = (uint32_t)(msg & 0xFFFFFFFFULL);
    uint32_t msg_hi = (uint32_t)(msg >> 32);
    asc->mmio.write32(asc->mmio.ctx, APPLE_AUDIO_ASC_A2I_SEND0, msg_lo);
    asc->mmio.write32(asc->mmio.ctx, APPLE_AUDIO_ASC_A2I_SEND1,
                      (msg_hi & 0x00FFFFFFU) | ((uint32_t)ep << 24));
    return 0;
}

static int iop_asc_mmio_recv(void *ctx, uint8_t *ep_out, uint64_t *msg_out) {
    apple_iop_asc_mmio_ctx_t *asc = (apple_iop_asc_mmio_ctx_t *)ctx;
    if (!asc || !asc->mmio.read32 || !ep_out || !msg_out) {
        return -1;
    }

    uint32_t ctrl = asc->mmio.read32(asc->mmio.ctx, APPLE_AUDIO_ASC_I2A_CTRL);
    if ((ctrl & APPLE_AUDIO_ASC_CTRL_EMPTY) != 0U) {
        return 0;
    }

    uint32_t lo = asc->mmio.read32(asc->mmio.ctx, APPLE_AUDIO_ASC_I2A_RECV0);
    uint32_t hi = asc->mmio.read32(asc->mmio.ctx, APPLE_AUDIO_ASC_I2A_RECV1);
    *ep_out  = (uint8_t)((hi >> 24) & 0xFFU);
    *msg_out = ((uint64_t)(hi & 0x00FFFFFFU) << 32) | (uint64_t)lo;
    return 1;
}

static void iop_asc_mmio_udelay(void *ctx, uint32_t us) {
    apple_iop_asc_mmio_ctx_t *asc = (apple_iop_asc_mmio_ctx_t *)ctx;
    if (asc && asc->delay_us) {
        asc->delay_us(asc->delay_ctx, us);
    }
}

apple_aud_status_t apple_audio_iop_bind_asc_mmio(apple_iop_asc_mmio_ctx_t *asc_ctx,
                                                 const apple_mmio_ops_t *mmio,
                                                 void (*delay_us)(void *ctx, uint32_t us),
                                                 void *delay_ctx,
                                                 apple_iop_mbox_ops_t *ops_out) {
    if (!asc_ctx || !mmio || !mmio->read32 || !mmio->write32 || !ops_out) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_aud_memzero(asc_ctx, sizeof(*asc_ctx));
    asc_ctx->mmio      = *mmio;
    asc_ctx->delay_us  = delay_us;
    asc_ctx->delay_ctx = delay_ctx;

    ops_out->ctx      = asc_ctx;
    ops_out->send_msg = iop_asc_mmio_send;
    ops_out->recv_msg = iop_asc_mmio_recv;
    ops_out->udelay   = iop_asc_mmio_udelay;
    return APPLE_AUD_OK;
}

/* ==========================================================================
 * RTKit System & Audio Endpoint IPC Engine
 * ========================================================================== */

static apple_aud_status_t iop_service_sys_msg(apple_audio_iop_t *iop,
                                              uint8_t ep,
                                              uint64_t rx) {
    uint32_t msg_type = (uint32_t)((rx >> APPLE_IOP_MGMT_TYPE_SHIFT) & APPLE_IOP_MGMT_TYPE_MASK);

    if (ep == APPLE_IOP_RTKIT_EP_CRASHLOG && msg_type == APPLE_IOP_SYS_BUF_REQ) {
        iop->rtkit_crashed = true;
        return APPLE_AUD_ERR_IO;
    }

    if (ep == APPLE_IOP_RTKIT_EP_SYSLOG && msg_type == APPLE_IOP_SYS_SYSLOG_LOG) {
        if (iop->mbox.send_msg(iop->mbox.ctx, ep, rx) != 0) {
            return APPLE_AUD_ERR_IO;
        }
        iop->rtkit_sys_acks++;
        return APPLE_AUD_OK;
    }

    if (ep == APPLE_IOP_RTKIT_EP_IOREPORT &&
        (msg_type == APPLE_IOP_SYS_IOREPORT_ACK8 ||
         msg_type == APPLE_IOP_SYS_IOREPORT_ACKC)) {
        if (iop->mbox.send_msg(iop->mbox.ctx, ep, rx) != 0) {
            return APPLE_AUD_ERR_IO;
        }
        iop->rtkit_sys_acks++;
        return APPLE_AUD_OK;
    }

    if (ep == APPLE_IOP_RTKIT_EP_OSLOG) {
        uint32_t oslog_type = (uint32_t)((rx >> APPLE_IOP_OSLOG_TYPE_SHIFT) & 0xFFU);
        if (oslog_type == APPLE_IOP_OSLOG_INIT_V12) {
            uint64_t ack = (uint64_t)APPLE_IOP_OSLOG_ACK_V12 << APPLE_IOP_OSLOG_TYPE_SHIFT;
            if (iop->mbox.send_msg(iop->mbox.ctx, ep, ack) != 0) {
                return APPLE_AUD_ERR_IO;
            }
            iop->rtkit_sys_acks++;
            return APPLE_AUD_OK;
        }
        if (msg_type == APPLE_IOP_SYS_OSLOG_INIT) {
            uint64_t ack = (uint64_t)APPLE_IOP_SYS_OSLOG_ACK << APPLE_IOP_MGMT_TYPE_SHIFT;
            if (iop->mbox.send_msg(iop->mbox.ctx, ep, ack) != 0) {
                return APPLE_AUD_ERR_IO;
            }
            iop->rtkit_sys_acks++;
            return APPLE_AUD_OK;
        }
    }

    return APPLE_AUD_OK;
}

static void iop_handle_audio_msg(apple_audio_iop_t *iop, uint64_t rx) {
    uint32_t op        = (uint32_t)(rx & APPLE_IOP_AUD_OP_MASK);
    uint32_t stream_id = (uint32_t)((rx >> APPLE_IOP_AUD_STREAM_SHIFT) & APPLE_IOP_AUD_STREAM_MASK);
    if (stream_id >= APPLE_IOP_MAX_STREAMS) {
        return;
    }
    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (op == APPLE_IOP_EVT_POS_UPDATE) {
        uint32_t delta_frames = (uint32_t)(rx >> APPLE_IOP_AUD_ARG_SHIFT);
        uint32_t frame_bytes = ((s->channels > 0U) ? s->channels : 2U) * 4U;
        s->frames_transferred += (uint64_t)delta_frames;
        s->total_bytes_transferred += (uint64_t)delta_frames * (uint64_t)frame_bytes;
        if (s->dma_bytes > 0U) {
            s->hw_ring_offset = (uint32_t)(s->total_bytes_transferred % (uint64_t)s->dma_bytes);
        }
    } else if (op == APPLE_IOP_EVT_XRUN) {
        s->xrun_count++;
    }
}

static void iop_drain_shared_rsp(apple_audio_iop_t *iop) {
    apple_iop_ipc_ring_t *r = iop->shared_ring;
    if (!r || r->magic != APPLE_IOP_IPC_RING_MAGIC) {
        return;
    }

    for (uint32_t guard = 0U; guard < APPLE_IOP_IPC_RING_DEPTH; ++guard) {
        if (r->rx_cons == r->rx_prod) {
            break;
        }
        uint32_t idx = r->rx_cons % APPLE_IOP_IPC_RING_DEPTH;
        apple_iop_ipc_desc_t desc = r->rsp[idx];
        r->rx_cons++;

        if (desc.stream_id < APPLE_IOP_MAX_STREAMS) {
            apple_iop_stream_t *s = &iop->streams[desc.stream_id];
            if (desc.hw_frames > s->frames_transferred) {
                uint32_t frame_bytes = ((s->channels > 0U) ? s->channels : 2U) * 4U;
                s->frames_transferred = desc.hw_frames;
                s->total_bytes_transferred = desc.hw_frames * (uint64_t)frame_bytes;
                s->hw_ring_offset = desc.hw_ring_off;
            }
        }
    }
}

static apple_aud_status_t iop_wait_mgmt_ack(apple_audio_iop_t *iop,
                                            uint32_t expected_type,
                                            uint64_t *payload_out) {
    for (uint32_t poll = 0U; poll < IOP_POLL_LIMIT; ++poll) {
        uint8_t ep = 0U;
        uint64_t rx = 0ULL;
        int rc = iop->mbox.recv_msg(iop->mbox.ctx, &ep, &rx);
        if (rc < 0) {
            return APPLE_AUD_ERR_IO;
        }
        if (rc == 0) {
            if (iop->mbox.udelay) {
                iop->mbox.udelay(iop->mbox.ctx, 10U);
            }
            continue;
        }
        if (ep == APPLE_IOP_RTKIT_EP_MGMT) {
            uint32_t t = (uint32_t)((rx >> APPLE_IOP_MGMT_TYPE_SHIFT) & APPLE_IOP_MGMT_TYPE_MASK);
            if (t == expected_type) {
                if (payload_out) {
                    *payload_out = rx;
                }
                return APPLE_AUD_OK;
            }
            if (t == APPLE_IOP_MGMT_EPMAP) {
                iop->ep_bitmap |= (rx & 0xFFFFFFFFULL);
                if (expected_type == APPLE_IOP_MGMT_EPMAP) {
                    if (payload_out) {
                        *payload_out = rx;
                    }
                    return APPLE_AUD_OK;
                }
            }
        } else if (ep == APPLE_IOP_RTKIT_EP_AUDIO) {
            iop_handle_audio_msg(iop, rx);
        } else {
            apple_aud_status_t st = iop_service_sys_msg(iop, ep, rx);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
    }
    return APPLE_AUD_ERR_TIMEOUT;
}

static apple_aud_status_t iop_submit_cmd(apple_audio_iop_t *iop,
                                         uint32_t opcode,
                                         uint32_t stream_id,
                                         const apple_iop_ipc_desc_t *cmd_in,
                                         apple_iop_ipc_desc_t *rsp_out) {
    if (!iop || !iop->initialized || !iop->audio_ep_ready || iop->rtkit_crashed) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    apple_iop_ipc_ring_t *r = iop->shared_ring;
    if (!r || r->magic != APPLE_IOP_IPC_RING_MAGIC) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    uint32_t seq = iop->next_seq_id++;
    if (seq == 0U) {
        seq = iop->next_seq_id++;
    }

    /* Enqueue command descriptor into shared TX ring */
    uint32_t idx = r->tx_prod % APPLE_IOP_IPC_RING_DEPTH;
    apple_iop_ipc_desc_t desc;
    if (cmd_in) {
        desc = *cmd_in;
    } else {
        apple_aud_memzero(&desc, sizeof(desc));
    }
    desc.opcode    = opcode;
    desc.seq_id    = seq;
    desc.stream_id = stream_id;
    desc.status    = APPLE_AUD_OK;
    r->cmd[idx]    = desc;
    r->tx_prod++;

    /* Ring audio endpoint doorbell via RTKit mailbox */
    uint64_t mbox_msg = ((uint64_t)(opcode & APPLE_IOP_AUD_OP_MASK)) |
                        (((uint64_t)seq & APPLE_IOP_AUD_SEQ_MASK) << APPLE_IOP_AUD_SEQ_SHIFT) |
                        (((uint64_t)stream_id & APPLE_IOP_AUD_STREAM_MASK) << APPLE_IOP_AUD_STREAM_SHIFT);
    if (iop->mbox.send_msg(iop->mbox.ctx, APPLE_IOP_RTKIT_EP_AUDIO, mbox_msg) != 0) {
        return APPLE_AUD_ERR_IO;
    }

    /* Wait for matching completion on mailbox + shared RX completion ring */
    for (uint32_t poll = 0U; poll < IOP_POLL_LIMIT; ++poll) {
        if (r->rx_cons != r->rx_prod) {
            uint32_t ridx = r->rx_cons % APPLE_IOP_IPC_RING_DEPTH;
            apple_iop_ipc_desc_t rdesc = r->rsp[ridx];
            if (rdesc.seq_id == seq && rdesc.opcode == opcode) {
                r->rx_cons++;
                if (rsp_out) {
                    *rsp_out = rdesc;
                }
                return (rdesc.status == APPLE_AUD_OK) ? APPLE_AUD_OK : (apple_aud_status_t)rdesc.status;
            }
            iop_drain_shared_rsp(iop);
        }

        uint8_t ep = 0U;
        uint64_t rx = 0ULL;
        int rc = iop->mbox.recv_msg(iop->mbox.ctx, &ep, &rx);
        if (rc < 0) {
            return APPLE_AUD_ERR_IO;
        }
        if (rc == 0) {
            if (iop->mbox.udelay) {
                iop->mbox.udelay(iop->mbox.ctx, 10U);
            }
            continue;
        }

        if (ep == APPLE_IOP_RTKIT_EP_AUDIO) {
            uint32_t rx_op  = (uint32_t)(rx & APPLE_IOP_AUD_OP_MASK);
            uint32_t rx_seq = (uint32_t)((rx >> APPLE_IOP_AUD_SEQ_SHIFT) & APPLE_IOP_AUD_SEQ_MASK);
            if (rx_op == opcode && rx_seq == (seq & 0xFFU)) {
                /* Check if shared RX ring also carries a matching descriptor */
                if (r->rx_cons != r->rx_prod) {
                    uint32_t ridx = r->rx_cons % APPLE_IOP_IPC_RING_DEPTH;
                    apple_iop_ipc_desc_t rdesc = r->rsp[ridx];
                    if (rdesc.seq_id == seq) {
                        r->rx_cons++;
                        if (rsp_out) {
                            *rsp_out = rdesc;
                        }
                        return (rdesc.status == APPLE_AUD_OK)
                                   ? APPLE_AUD_OK
                                   : (apple_aud_status_t)rdesc.status;
                    }
                }
                if (rsp_out) {
                    apple_aud_memzero(rsp_out, sizeof(*rsp_out));
                    rsp_out->opcode    = rx_op;
                    rsp_out->seq_id    = seq;
                    rsp_out->stream_id = stream_id;
                    rsp_out->hw_frames = (uint64_t)(rx >> APPLE_IOP_AUD_ARG_SHIFT);
                }
                return APPLE_AUD_OK;
            }
            iop_handle_audio_msg(iop, rx);
        } else if (ep != APPLE_IOP_RTKIT_EP_MGMT) {
            apple_aud_status_t st = iop_service_sys_msg(iop, ep, rx);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
    }

    return APPLE_AUD_ERR_TIMEOUT;
}

apple_aud_status_t apple_audio_iop_init(apple_audio_iop_t *iop,
                                        apple_audio_soc_t soc,
                                        const apple_iop_mbox_ops_t *mbox,
                                        apple_iop_ipc_ring_t *shared_ring,
                                        uint64_t shared_ring_iova) {
    if (!iop || !mbox || !mbox->send_msg || !mbox->recv_msg) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (!apple_audio_soc_uses_iop_audio(soc)) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    apple_aud_memzero(iop, sizeof(*iop));
    iop->soc              = soc;
    iop->mbox             = *mbox;
    iop->shared_ring      = shared_ring ? shared_ring : &iop->local_ring_storage;
    iop->shared_ring_iova = shared_ring_iova;
    iop->next_seq_id      = 1U;
    iop->hw_trace_pending = true; /* Clean-room M4 protocol pending live endpoint trace */

    apple_aud_memzero(iop->shared_ring, sizeof(*iop->shared_ring));
    iop->shared_ring->magic   = APPLE_IOP_IPC_RING_MAGIC;
    iop->shared_ring->version = 1U;

    for (uint32_t i = 0U; i < APPLE_IOP_MAX_STREAMS; ++i) {
        iop->streams[i].stream_id = i;
        iop->streams[i].state     = APPLE_IOP_STREAM_CLOSED;
    }

    /* 1. RTKit Management HELLO handshake (v11..v12) */
    uint64_t hello = ((uint64_t)APPLE_IOP_MGMT_HELLO << APPLE_IOP_MGMT_TYPE_SHIFT) |
                     ((uint64_t)APPLE_IOP_RTKIT_MAX_VER << 16) |
                     (uint64_t)APPLE_IOP_RTKIT_MIN_VER;
    if (iop->mbox.send_msg(iop->mbox.ctx, APPLE_IOP_RTKIT_EP_MGMT, hello) != 0) {
        return APPLE_AUD_ERR_IO;
    }
    uint64_t ack = 0ULL;
    apple_aud_status_t st = iop_wait_mgmt_ack(iop, APPLE_IOP_MGMT_HELLO_ACK, &ack);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    iop->rtkit_version = (uint32_t)(ack & 0xFFFFU);
    if (iop->rtkit_version == 0U) {
        iop->rtkit_version = APPLE_IOP_RTKIT_MAX_VER;
    }
    iop->rtkit_booted = true;

    /* 2. Power ON IOP & discover/start Audio Endpoint (0x20) */
    uint64_t pwr_on = ((uint64_t)APPLE_IOP_MGMT_SET_IOP_PWR << APPLE_IOP_MGMT_TYPE_SHIFT) |
                      (uint64_t)APPLE_IOP_PWR_STATE_ON;
    if (iop->mbox.send_msg(iop->mbox.ctx, APPLE_IOP_RTKIT_EP_MGMT, pwr_on) != 0) {
        return APPLE_AUD_ERR_IO;
    }
    st = iop_wait_mgmt_ack(iop, APPLE_IOP_MGMT_IOP_PWR_ACK, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }
    iop->iop_power_state = APPLE_IOP_PWR_STATE_ON;

    uint64_t start_ep = ((uint64_t)APPLE_IOP_MGMT_EPMAP << APPLE_IOP_MGMT_TYPE_SHIFT) |
                        (1ULL << APPLE_IOP_RTKIT_EP_AUDIO);
    if (iop->mbox.send_msg(iop->mbox.ctx, APPLE_IOP_RTKIT_EP_MGMT, start_ep) != 0) {
        return APPLE_AUD_ERR_IO;
    }
    st = iop_wait_mgmt_ack(iop, APPLE_IOP_MGMT_EPMAP_ACK, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    iop->ep_bitmap     |= (1ULL << APPLE_IOP_RTKIT_EP_AUDIO);
    iop->audio_ep_ready = true;
    iop->initialized    = true;

    /* 3. Register shared command/completion IPC ring with Audio Endpoint 0x20 */
    apple_iop_ipc_desc_t ring_cmd;
    apple_aud_memzero(&ring_cmd, sizeof(ring_cmd));
    ring_cmd.dma_iova  = iop->shared_ring_iova;
    ring_cmd.dma_bytes = (uint32_t)sizeof(apple_iop_ipc_ring_t);
    return iop_submit_cmd(iop, APPLE_IOP_CMD_RING_INIT, 0U, &ring_cmd, NULL);
}

apple_aud_status_t apple_audio_iop_open_stream(apple_audio_iop_t *iop,
                                               uint32_t stream_id,
                                               apple_iop_dir_t dir) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (s->state == APPLE_IOP_STREAM_RUNNING) {
        return APPLE_AUD_ERR_BUSY;
    }

    apple_iop_ipc_desc_t cmd;
    apple_aud_memzero(&cmd, sizeof(cmd));
    cmd.dir = (uint32_t)dir;
    apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_OPEN_STREAM, stream_id, &cmd, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    s->dir                     = dir;
    s->state                   = APPLE_IOP_STREAM_OPEN;
    s->frames_transferred      = 0ULL;
    s->total_bytes_transferred = 0ULL;
    s->hw_ring_offset          = 0U;
    s->xrun_count              = 0U;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_set_format(apple_audio_iop_t *iop,
                                              uint32_t stream_id,
                                              uint32_t sample_rate_hz,
                                              uint32_t bits_per_sample,
                                              uint32_t channels,
                                              uint32_t slot_mask) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (sample_rate_hz != 48000U && sample_rate_hz != 96000U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    if (bits_per_sample != 24U && bits_per_sample != 32U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    if (channels == 0U || channels > APPLE_AUDIO_MAX_SPEAKERS) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (s->state == APPLE_IOP_STREAM_CLOSED) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (s->state == APPLE_IOP_STREAM_RUNNING) {
        return APPLE_AUD_ERR_BUSY;
    }

    apple_iop_ipc_desc_t cmd;
    apple_aud_memzero(&cmd, sizeof(cmd));
    cmd.dir             = (uint32_t)s->dir;
    cmd.sample_rate_hz  = sample_rate_hz;
    cmd.bits_per_sample = bits_per_sample;
    cmd.channels        = channels;
    cmd.slot_mask       = slot_mask;

    apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_SET_FORMAT, stream_id, &cmd, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    s->sample_rate_hz  = sample_rate_hz;
    s->bits_per_sample = bits_per_sample;
    s->channels        = channels;
    s->slot_mask       = slot_mask;
    s->state           = APPLE_IOP_STREAM_CONFIGURED;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_register_dma(apple_audio_iop_t *iop,
                                                uint32_t stream_id,
                                                uint64_t dma_iova,
                                                uint32_t dma_bytes,
                                                uint32_t period_bytes) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (dma_iova == 0ULL || (dma_iova & (APPLE_AUDIO_PAGE_SIZE - 1U)) != 0ULL ||
        dma_bytes == 0U || (dma_bytes & (APPLE_AUDIO_PAGE_SIZE - 1U)) != 0ULL) {
        return APPLE_AUD_ERR_ALIGNMENT;
    }
    if (period_bytes == 0U || period_bytes > dma_bytes ||
        (dma_bytes % period_bytes) != 0U || (period_bytes & 63U) != 0U) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (s->state < APPLE_IOP_STREAM_CONFIGURED) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (s->state == APPLE_IOP_STREAM_RUNNING) {
        return APPLE_AUD_ERR_BUSY;
    }

    apple_iop_ipc_desc_t cmd;
    apple_aud_memzero(&cmd, sizeof(cmd));
    cmd.dir          = (uint32_t)s->dir;
    cmd.dma_iova     = dma_iova;
    cmd.dma_bytes    = dma_bytes;
    cmd.period_bytes = period_bytes;

    apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_REG_DMA_BUF, stream_id, &cmd, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    s->dma_iova       = dma_iova;
    s->dma_bytes      = dma_bytes;
    s->period_bytes   = period_bytes;
    s->hw_ring_offset = 0U;
    s->state          = APPLE_IOP_STREAM_DMA_BOUND;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_start_stream(apple_audio_iop_t *iop,
                                                uint32_t stream_id) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (s->state < APPLE_IOP_STREAM_CONFIGURED) {
        return APPLE_AUD_ERR_NOT_READY;
    }
    if (s->state == APPLE_IOP_STREAM_RUNNING) {
        return APPLE_AUD_OK;
    }

    apple_iop_ipc_desc_t cmd;
    apple_aud_memzero(&cmd, sizeof(cmd));
    cmd.dir = (uint32_t)s->dir;
    apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_START_STREAM, stream_id, &cmd, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    s->state = APPLE_IOP_STREAM_RUNNING;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_stop_stream(apple_audio_iop_t *iop,
                                               uint32_t stream_id) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (s->state == APPLE_IOP_STREAM_CLOSED || s->state == APPLE_IOP_STREAM_STOPPED) {
        return APPLE_AUD_OK;
    }
    if (s->state != APPLE_IOP_STREAM_RUNNING) {
        s->state = APPLE_IOP_STREAM_STOPPED;
        return APPLE_AUD_OK;
    }

    apple_iop_ipc_desc_t cmd;
    apple_aud_memzero(&cmd, sizeof(cmd));
    cmd.dir = (uint32_t)s->dir;
    apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_STOP_STREAM, stream_id, &cmd, NULL);
    if (st != APPLE_AUD_OK) {
        return st;
    }

    s->state = APPLE_IOP_STREAM_STOPPED;
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_close_stream(apple_audio_iop_t *iop,
                                                uint32_t stream_id) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }
    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (s->state == APPLE_IOP_STREAM_CLOSED) {
        return APPLE_AUD_OK;
    }
    if (s->state == APPLE_IOP_STREAM_RUNNING) {
        (void)apple_audio_iop_stop_stream(iop, stream_id);
    }

    apple_iop_ipc_desc_t cmd;
    apple_aud_memzero(&cmd, sizeof(cmd));
    cmd.dir = (uint32_t)s->dir;
    apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_CLOSE_STREAM, stream_id, &cmd, NULL);

    s->state        = APPLE_IOP_STREAM_CLOSED;
    s->dma_iova     = 0ULL;
    s->dma_bytes    = 0U;
    s->period_bytes = 0U;
    return st;
}

apple_aud_status_t apple_audio_iop_poll_events(apple_audio_iop_t *iop) {
    if (!iop || !iop->initialized) {
        return APPLE_AUD_ERR_NOT_READY;
    }

    iop_drain_shared_rsp(iop);
    for (uint32_t i = 0U; i < 32U; ++i) {
        uint8_t ep = 0U;
        uint64_t rx = 0ULL;
        int rc = iop->mbox.recv_msg(iop->mbox.ctx, &ep, &rx);
        if (rc < 0) {
            return APPLE_AUD_ERR_IO;
        }
        if (rc == 0) {
            break;
        }
        if (ep == APPLE_IOP_RTKIT_EP_AUDIO) {
            iop_handle_audio_msg(iop, rx);
        } else if (ep != APPLE_IOP_RTKIT_EP_MGMT) {
            apple_aud_status_t st = iop_service_sys_msg(iop, ep, rx);
            if (st != APPLE_AUD_OK) {
                return st;
            }
        }
    }
    iop_drain_shared_rsp(iop);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_get_position(apple_audio_iop_t *iop,
                                                uint32_t stream_id,
                                                bool query_hw,
                                                uint64_t *frames_out,
                                                uint64_t *bytes_out,
                                                uint32_t *ring_off_out) {
    if (!iop || !iop->initialized || stream_id >= APPLE_IOP_MAX_STREAMS) {
        return APPLE_AUD_ERR_INVALID;
    }

    apple_iop_stream_t *s = &iop->streams[stream_id];
    if (query_hw && s->state == APPLE_IOP_STREAM_RUNNING) {
        apple_iop_ipc_desc_t cmd, rsp;
        apple_aud_memzero(&cmd, sizeof(cmd));
        apple_aud_memzero(&rsp, sizeof(rsp));
        cmd.dir = (uint32_t)s->dir;
        apple_aud_status_t st = iop_submit_cmd(iop, APPLE_IOP_CMD_GET_POS, stream_id, &cmd, &rsp);
        if (st != APPLE_AUD_OK) {
            return st;
        }
        if (rsp.hw_frames > s->frames_transferred) {
            uint32_t frame_bytes = ((s->channels > 0U) ? s->channels : 2U) * 4U;
            s->frames_transferred = rsp.hw_frames;
            s->total_bytes_transferred = rsp.hw_frames * (uint64_t)frame_bytes;
            s->hw_ring_offset = (s->dma_bytes > 0U)
                                    ? ((rsp.hw_ring_off != 0U)
                                           ? (rsp.hw_ring_off % s->dma_bytes)
                                           : (uint32_t)(s->total_bytes_transferred % (uint64_t)s->dma_bytes))
                                    : rsp.hw_ring_off;
        }
    } else {
        (void)apple_audio_iop_poll_events(iop);
    }

    if (frames_out) {
        *frames_out = s->frames_transferred;
    }
    if (bytes_out) {
        *bytes_out = s->total_bytes_transferred;
    }
    if (ring_off_out) {
        *ring_off_out = s->hw_ring_offset;
    }
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_audio_iop_shutdown(apple_audio_iop_t *iop) {
    if (!iop) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (!iop->initialized) {
        return APPLE_AUD_OK;
    }

    apple_aud_status_t first_err = APPLE_AUD_OK;
    for (uint32_t i = 0U; i < APPLE_IOP_MAX_STREAMS; ++i) {
        if (iop->streams[i].state != APPLE_IOP_STREAM_CLOSED) {
            apple_aud_status_t st = apple_audio_iop_close_stream(iop, i);
            if (st != APPLE_AUD_OK && first_err == APPLE_AUD_OK) {
                first_err = st;
            }
        }
    }

    if (iop->mbox.send_msg && !iop->rtkit_crashed) {
        uint64_t pwr_off = ((uint64_t)APPLE_IOP_MGMT_SET_IOP_PWR << APPLE_IOP_MGMT_TYPE_SHIFT) |
                           (uint64_t)APPLE_IOP_PWR_STATE_OFF;
        if (iop->mbox.send_msg(iop->mbox.ctx, APPLE_IOP_RTKIT_EP_MGMT, pwr_off) == 0) {
            (void)iop_wait_mgmt_ack(iop, APPLE_IOP_MGMT_IOP_PWR_ACK, NULL);
        }
    }

    iop->iop_power_state = APPLE_IOP_PWR_STATE_OFF;
    iop->audio_ep_ready  = false;
    iop->initialized     = false;
    return first_err;
}

/* ==========================================================================
 * HDMI / DisplayPort Audio Endpoint ELD & CEA-861 Audio InfoFrame
 * ========================================================================== */

void apple_hdmi_audio_init(apple_hdmi_audio_state_t *hdmi) {
    if (!hdmi) {
        return;
    }
    apple_aud_memzero(hdmi, sizeof(*hdmi));
    hdmi->max_channels          = 2U;
    hdmi->sample_rate_mask      = APPLE_HDMI_RATE_48KHZ;
    hdmi->format_mask           = APPLE_HDMI_FMT_LPCM_16 | APPLE_HDMI_FMT_LPCM_24;
    hdmi->active_sample_rate_hz = 48000U;
    hdmi->active_channels       = 2U;
    hdmi->active_bits_per_sample = 16U;
}

apple_aud_status_t apple_hdmi_audio_build_infoframe(apple_hdmi_audio_state_t *hdmi,
                                                    uint32_t sample_rate_hz,
                                                    uint32_t channels,
                                                    uint32_t bits_per_sample) {
    if (!hdmi || channels == 0U || channels > 8U) {
        return APPLE_AUD_ERR_INVALID;
    }
    if (sample_rate_hz != 48000U && sample_rate_hz != 96000U && sample_rate_hz != 192000U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }
    if (bits_per_sample != 16U && bits_per_sample != 24U && bits_per_sample != 32U) {
        return APPLE_AUD_ERR_UNSUPPORTED;
    }

    hdmi->active_sample_rate_hz  = sample_rate_hz;
    hdmi->active_channels        = channels;
    hdmi->active_bits_per_sample = bits_per_sample;

    apple_aud_memzero(hdmi->audio_infoframe, sizeof(hdmi->audio_infoframe));
    /* CEA-861-G Audio InfoFrame Header: Type=0x84, Version=0x01, Length=10 (0x0A) */
    hdmi->audio_infoframe[0] = 0x84U;
    hdmi->audio_infoframe[1] = 0x01U;
    hdmi->audio_infoframe[2] = 0x0AU;

    /* PB1: CT=0 (refer to stream header), CC = channels - 1 */
    hdmi->audio_infoframe[4] = (uint8_t)((channels - 1U) & 0x07U);

    /* PB2: SF[4:2] (3=48k, 5=96k, 7=192k), SS[1:0] (1=16b, 3=24b) */
    uint8_t sf = (sample_rate_hz == 192000U) ? 7U : ((sample_rate_hz == 96000U) ? 5U : 3U);
    uint8_t ss = (bits_per_sample == 16U) ? 1U : 3U;
    hdmi->audio_infoframe[5] = (uint8_t)((sf << 2) | ss);

    /* PB4: Channel/Speaker Allocation CA (0x00=2ch, 0x0B=5.1, 0x13=7.1) */
    if (channels >= 8U) {
        hdmi->audio_infoframe[7] = 0x13U;
    } else if (channels >= 6U) {
        hdmi->audio_infoframe[7] = 0x0BU;
    } else {
        hdmi->audio_infoframe[7] = 0x00U;
    }

    /* Byte 3 = Checksum so sum(bytes 0..13) & 0xFF == 0 */
    uint32_t sum = 0U;
    for (uint32_t i = 0U; i < APPLE_HDMI_AUDIO_INFOFRAME_SZ; ++i) {
        if (i != 3U) {
            sum += (uint32_t)hdmi->audio_infoframe[i];
        }
    }
    hdmi->audio_infoframe[3] = (uint8_t)((256U - (sum & 0xFFU)) & 0xFFU);
    return APPLE_AUD_OK;
}

apple_aud_status_t apple_hdmi_audio_update_eld(apple_hdmi_audio_state_t *hdmi,
                                               uint32_t port_index,
                                               bool connected,
                                               const uint8_t *eld,
                                               uint32_t eld_len,
                                               bool *changed_out) {
    if (!hdmi) {
        return APPLE_AUD_ERR_INVALID;
    }

    bool prev_conn = hdmi->connected;
    uint32_t prev_port = hdmi->port_index;
    uint32_t prev_ch = hdmi->max_channels;
    uint32_t prev_rates = hdmi->sample_rate_mask;
    uint32_t prev_jack_changes = hdmi->jack_change_count;

    if (!connected) {
        apple_hdmi_audio_init(hdmi);
        hdmi->port_index = port_index;
        hdmi->jack_change_count = prev_jack_changes;
        bool changed = (prev_conn != false);
        if (changed) {
            hdmi->jack_change_count++;
        }
        if (changed_out) {
            *changed_out = changed;
        }
        return APPLE_AUD_OK;
    }

    hdmi->connected  = true;
    hdmi->port_index = port_index;
    hdmi->max_channels     = 2U;
    hdmi->sample_rate_mask = APPLE_HDMI_RATE_48KHZ;
    hdmi->format_mask      = APPLE_HDMI_FMT_LPCM_16 | APPLE_HDMI_FMT_LPCM_24;
    apple_aud_memzero(hdmi->monitor_name, sizeof(hdmi->monitor_name));
    apple_aud_memzero(hdmi->eld_bytes, sizeof(hdmi->eld_bytes));
    hdmi->eld_len = 0U;

    if (eld && eld_len > 0U) {
        uint32_t copy_len = (eld_len > APPLE_HDMI_MAX_ELD_BYTES) ? APPLE_HDMI_MAX_ELD_BYTES : eld_len;
        for (uint32_t i = 0U; i < copy_len; ++i) {
            hdmi->eld_bytes[i] = eld[i];
        }
        hdmi->eld_len = (uint8_t)copy_len;

        /* HDA/CEA ELD Baseline Header (minimum 20 bytes):
         *   [0] bits[7:3] = ELD_Ver (2 = CEA-861D+)
         *   [2] = Baseline_ELD_Len (in dwords)
         *   [4] bits[4:0] = MNL (Monitor Name Length, <= 15)
         *   [5] bits[7:4] = SAD_Count
         *   [20 .. 20+MNL-1] = Monitor Name ASCII
         *   [20+MNL ..] = SAD_Count x 3-byte CEA Short Audio Descriptors */
        if (copy_len >= 20U) {
            uint32_t mnl       = (uint32_t)(eld[4] & 0x1FU);
            uint32_t sad_count = (uint32_t)((eld[5] >> 4) & 0x0FU);
            if (mnl > 15U) {
                mnl = 15U;
            }
            for (uint32_t i = 0U; i < mnl && (20U + i) < copy_len; ++i) {
                uint8_t ch = eld[20U + i];
                hdmi->monitor_name[i] = (ch >= 0x20U && ch <= 0x7EU) ? (char)ch : ' ';
            }
            uint32_t sad_off = 20U + (uint32_t)(eld[4] & 0x1FU);
            for (uint32_t s = 0U; s < sad_count && (sad_off + (s * 3U) + 2U) < copy_len; ++s) {
                const uint8_t *sad = &eld[sad_off + (s * 3U)];
                uint8_t fmt_code = (uint8_t)((sad[0] >> 3) & 0x0FU);
                if (fmt_code == 1U) { /* LPCM */
                    uint32_t ch = (uint32_t)(sad[0] & 0x07U) + 1U;
                    if (ch > hdmi->max_channels) {
                        hdmi->max_channels = ch;
                    }
                    if ((sad[1] & (1U << 2)) != 0U) hdmi->sample_rate_mask |= APPLE_HDMI_RATE_48KHZ;
                    if ((sad[1] & (1U << 4)) != 0U) hdmi->sample_rate_mask |= APPLE_HDMI_RATE_96KHZ;
                    if ((sad[1] & (1U << 6)) != 0U) hdmi->sample_rate_mask |= APPLE_HDMI_RATE_192KHZ;
                    hdmi->cea_sad[0] = sad[0];
                    hdmi->cea_sad[1] = sad[1];
                    hdmi->cea_sad[2] = sad[2];
                }
            }
        }
    }

    (void)apple_hdmi_audio_build_infoframe(hdmi, 48000U, 2U, 16U);

    bool changed = (!prev_conn ||
                    prev_port != hdmi->port_index ||
                    prev_ch != hdmi->max_channels ||
                    prev_rates != hdmi->sample_rate_mask);
    if (changed) {
        hdmi->jack_change_count++;
    }
    if (changed_out) {
        *changed_out = changed;
    }
    return APPLE_AUD_OK;
}

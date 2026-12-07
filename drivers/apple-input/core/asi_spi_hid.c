/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Transport A — Apple SPI-HID (spi3) Protocol & Framing Core Implementation
 */

#include "asi_spi_hid.h"

uint16_t asi_crc16_ccitt(uint16_t seed, const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint16_t crc = seed;

    if (!data || size == 0u) {
        return seed;
    }

    while (size--) {
        crc ^= (uint16_t)((uint16_t)(*bytes++) << 8);
        for (unsigned int bit = 0; bit < 8u; ++bit) {
            if ((crc & 0x8000u) != 0u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

uint16_t asi_crc16_usb(uint16_t seed, const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint16_t crc = seed;

    if (!data || size == 0u) {
        return seed;
    }

    while (size--) {
        crc ^= *bytes++;
        for (unsigned int bit = 0; bit < 8u; ++bit) {
            crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0xA001u)
                             : (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

uint16_t asi_spi_crc16(asi_spi_crc_mode_t mode, const void *data, size_t size)
{
    if (mode == ASI_SPI_CRC_CCITT) {
        return asi_crc16_ccitt(0xFFFFu, data, size);
    }
    return asi_crc16_usb(0x0000u, data, size);
}

bool asi_spi_write_status_valid(const uint8_t *status, size_t size)
{
    static const uint8_t k_expected[ASI_SPI_WRITE_STATUS_SIZE] = {
        0xACu, 0x27u, 0x68u, 0xD5u
    };

    if (!status || size != sizeof(k_expected)) {
        return false;
    }
    return asi_memcmp(status, k_expected, sizeof(k_expected)) == 0;
}

asi_subdev_t asi_spi_device_to_subdev(uint8_t spi_dev)
{
    switch (spi_dev) {
    case ASI_SPI_DEV_MGMT:
        return ASI_SUBDEV_MGMT;
    case ASI_SPI_DEV_KEYBOARD:
        return ASI_SUBDEV_KEYBOARD;
    case ASI_SPI_DEV_TRACKPAD:
        return ASI_SUBDEV_TRACKPAD;
    default:
        return ASI_SUBDEV_UNKNOWN;
    }
}

uint8_t asi_spi_subdev_to_device(asi_subdev_t subdev)
{
    switch (subdev) {
    case ASI_SUBDEV_MGMT:
        return ASI_SPI_DEV_MGMT;
    case ASI_SUBDEV_KEYBOARD:
        return ASI_SPI_DEV_KEYBOARD;
    case ASI_SUBDEV_TRACKPAD:
        return ASI_SPI_DEV_TRACKPAD;
    default:
        return ASI_SPI_DEV_MGMT;
    }
}

asi_status_t asi_spi_packet_encode(asi_spi_crc_mode_t mode,
                                   uint8_t flags, uint8_t device,
                                   uint16_t offset, uint16_t remaining,
                                   const uint8_t *data, uint16_t length,
                                   uint8_t raw[ASI_SPI_PACKET_SIZE])
{
    uint16_t crc;

    if (!raw || (length > 0u && !data)) {
        return ASI_ERR_ARG;
    }
    if (length > ASI_SPI_PACKET_DATA_SIZE) {
        return ASI_ERR_LENGTH;
    }

    asi_memzero(raw, ASI_SPI_PACKET_SIZE);
    raw[0] = flags;
    raw[1] = device;
    asi_put_le16(raw + 2u, offset);
    asi_put_le16(raw + 4u, remaining);
    asi_put_le16(raw + 6u, length);
    if (length > 0u) {
        asi_memcpy(raw + ASI_SPI_HEADER_SIZE, data, length);
    }

    crc = asi_spi_crc16(mode, raw, ASI_SPI_PACKET_SIZE - ASI_SPI_CRC_SIZE);
    asi_put_le16(raw + ASI_SPI_PACKET_SIZE - ASI_SPI_CRC_SIZE, crc);
    return ASI_OK;
}

asi_status_t asi_spi_packet_decode(asi_spi_crc_mode_t mode,
                                   const uint8_t raw[ASI_SPI_PACKET_SIZE],
                                   asi_spi_packet_view_t *out)
{
    uint16_t computed;
    uint16_t wire_crc;
    uint16_t length;

    if (!raw || !out) {
        return ASI_ERR_ARG;
    }

    computed = asi_spi_crc16(mode, raw, ASI_SPI_PACKET_SIZE - ASI_SPI_CRC_SIZE);
    wire_crc = asi_get_le16(raw + ASI_SPI_PACKET_SIZE - ASI_SPI_CRC_SIZE);
    if (computed != wire_crc) {
        return ASI_ERR_CRC;
    }

    length = asi_get_le16(raw + 6u);
    if (length > ASI_SPI_PACKET_DATA_SIZE) {
        return ASI_ERR_LENGTH;
    }

    out->flags = raw[0];
    out->device = raw[1];
    out->offset = asi_get_le16(raw + 2u);
    out->remaining = asi_get_le16(raw + 4u);
    out->length = length;
    out->data = raw + ASI_SPI_HEADER_SIZE;
    return ASI_OK;
}

asi_status_t asi_spi_message_encode(asi_spi_crc_mode_t mode,
                                    uint8_t type, uint8_t report,
                                    uint8_t device, uint8_t id,
                                    uint16_t response_length,
                                    const uint8_t *payload,
                                    uint16_t payload_length,
                                    uint8_t *out_buf, size_t out_cap,
                                    size_t *out_len)
{
    size_t total;
    uint16_t crc;

    if (!out_buf || !out_len || (payload_length > 0u && !payload)) {
        return ASI_ERR_ARG;
    }
    total = (size_t)payload_length + 10u;
    if (total < payload_length || total > out_cap) {
        return ASI_ERR_LENGTH;
    }

    out_buf[0] = type;
    out_buf[1] = report;
    out_buf[2] = device;
    out_buf[3] = id;
    asi_put_le16(out_buf + 4u, response_length);
    asi_put_le16(out_buf + 6u, payload_length);
    if (payload_length > 0u) {
        asi_memcpy(out_buf + 8u, payload, payload_length);
    }

    crc = asi_spi_crc16(mode, out_buf, total - 2u);
    asi_put_le16(out_buf + total - 2u, crc);
    *out_len = total;
    return ASI_OK;
}

asi_status_t asi_spi_message_decode(asi_spi_crc_mode_t mode,
                                    const uint8_t *raw, size_t size,
                                    asi_spi_proto_msg_t *out)
{
    uint16_t payload_length;
    size_t expected;
    uint16_t computed;
    uint16_t wire_crc;

    if (!raw || !out) {
        return ASI_ERR_ARG;
    }
    if (size < 10u) {
        return ASI_ERR_LENGTH;
    }

    payload_length = asi_get_le16(raw + 6u);
    expected = (size_t)payload_length + 10u;
    if (expected < payload_length || size != expected) {
        return ASI_ERR_LENGTH;
    }

    computed = asi_spi_crc16(mode, raw, size - 2u);
    wire_crc = asi_get_le16(raw + size - 2u);
    if (computed != wire_crc) {
        return ASI_ERR_CRC;
    }

    out->type = raw[0];
    out->report = raw[1];
    out->device = raw[2];
    out->id = raw[3];
    out->response_length = asi_get_le16(raw + 4u);
    out->payload_length = payload_length;
    out->payload = raw + 8u;
    return ASI_OK;
}

void asi_spi_reassembler_reset(asi_spi_reassembler_t *state)
{
    if (state) {
        asi_memzero(state, sizeof(*state));
    }
}

asi_status_t asi_spi_reassembler_push(asi_spi_reassembler_t *state,
                                      const asi_spi_packet_view_t *packet,
                                      asi_spi_message_view_t *out_msg)
{
    size_t end;
    size_t total;

    if (!state || !packet || !out_msg || (packet->length > 0u && !packet->data)) {
        return ASI_ERR_ARG;
    }
    if (packet->length == 0u && packet->remaining > 0u) {
        asi_spi_reassembler_reset(state);
        return ASI_ERR_PROTO;
    }

    end = (size_t)packet->offset + packet->length;
    total = end + packet->remaining;
    if (end < packet->offset || total < end ||
        total > ASI_MAX_PAYLOAD_SIZE ||
        packet->length > ASI_SPI_PACKET_DATA_SIZE) {
        asi_spi_reassembler_reset(state);
        return ASI_ERR_LENGTH;
    }

    if (packet->offset == 0u) {
        state->active = true;
        state->flags = packet->flags;
        state->device = packet->device;
        state->used = 0u;
        state->total = total;
    } else if (!state->active ||
               packet->flags != state->flags ||
               packet->device != state->device ||
               packet->offset != state->used ||
               total != state->total) {
        asi_spi_reassembler_reset(state);
        return ASI_ERR_SEQ;
    }

    if (packet->length > 0u) {
        asi_memcpy(state->data + packet->offset, packet->data, packet->length);
    }
    state->used = end;

    if (packet->remaining > 0u) {
        return ASI_OK;
    }
    if (state->used != state->total) {
        asi_spi_reassembler_reset(state);
        return ASI_ERR_SEQ;
    }

    out_msg->flags = state->flags;
    out_msg->device = state->device;
    out_msg->data = state->data;
    out_msg->length = state->total;
    state->active = false;
    return ASI_COMPLETE;
}

asi_status_t asi_spi_encode_trackpad_dim_req(asi_spi_crc_mode_t mode,
                                             uint8_t msg_id,
                                             uint8_t raw[ASI_SPI_PACKET_SIZE])
{
    uint8_t msg[16];
    size_t msg_len = 0u;
    asi_status_t st;

    st = asi_spi_message_encode(mode, ASI_SPI_MSG_TYPE_GET_FEAT, 0xD9u,
                                0x00u, msg_id, 0x0020u,
                                NULL, 0u, msg, sizeof(msg), &msg_len);
    if (st != ASI_OK) {
        return st;
    }
    return asi_spi_packet_encode(mode, ASI_SPI_PKT_WRITE, ASI_SPI_DEV_TRACKPAD,
                                 0u, 0u, msg, (uint16_t)msg_len, raw);
}

asi_status_t asi_spi_encode_trackpad_mt_enable(asi_spi_crc_mode_t mode,
                                               uint8_t msg_id,
                                               uint8_t raw[ASI_SPI_PACKET_SIZE])
{
    uint8_t payload[2] = { 0x02u, 0x01u };
    uint8_t msg[16];
    size_t msg_len = 0u;
    asi_status_t st;

    st = asi_spi_message_encode(mode, ASI_SPI_MSG_TYPE_SET_FEAT, 0x02u,
                                0x00u, msg_id, 2u,
                                payload, 2u, msg, sizeof(msg), &msg_len);
    if (st != ASI_OK) {
        return st;
    }
    return asi_spi_packet_encode(mode, ASI_SPI_PKT_WRITE, ASI_SPI_DEV_TRACKPAD,
                                 0u, 0u, msg, (uint16_t)msg_len, raw);
}

/* ==========================================================================
 * Unified Transport Vtable Implementation (Transport A — SPI-HID)
 * ========================================================================== */

static asi_status_t spi_hid_v_init(void *impl)
{
    asi_spi_hid_t *ctx = (asi_spi_hid_t *)impl;

    if (!ctx || !ctx->bus.xfer) {
        return ASI_ERR_ARG;
    }
    asi_spi_reassembler_reset(&ctx->reassembler);
    ctx->tx_seq = 0u;
    ctx->rx_packets = 0u;
    ctx->tx_packets = 0u;
    ctx->crc_errors = 0u;
    if (ctx->bus.cs_reset) {
        ctx->bus.cs_reset(ctx->bus.ctx);
    }
    ctx->initialized = true;
    return ASI_OK;
}

static asi_status_t spi_hid_v_poll_rx(void *impl, asi_rx_event_t *out_event)
{
    asi_spi_hid_t *ctx = (asi_spi_hid_t *)impl;
    uint8_t tx_dummy[ASI_SPI_PACKET_SIZE];
    uint8_t rx_raw[ASI_SPI_PACKET_SIZE];
    asi_spi_packet_view_t pkt;
    asi_spi_message_view_t wire_msg;
    asi_spi_proto_msg_t proto;
    asi_status_t st;

    if (!ctx || !out_event) {
        return ASI_ERR_ARG;
    }
    if (!ctx->initialized) {
        return ASI_ERR_STATE;
    }
    if (ctx->bus.irq_asserted && !ctx->bus.irq_asserted(ctx->bus.ctx)) {
        return ASI_ERR_EMPTY;
    }

    asi_memzero(tx_dummy, sizeof(tx_dummy));
    asi_memzero(rx_raw, sizeof(rx_raw));
    st = ctx->bus.xfer(ctx->bus.ctx, tx_dummy, rx_raw, ASI_SPI_PACKET_SIZE);
    if (st != ASI_OK) {
        return st;
    }

    st = asi_spi_packet_decode(ctx->crc_mode, rx_raw, &pkt);
    if (st != ASI_OK) {
        if (st == ASI_ERR_CRC) {
            ctx->crc_errors++;
        }
        return st;
    }
    ctx->rx_packets++;

    st = asi_spi_reassembler_push(&ctx->reassembler, &pkt, &wire_msg);
    if (st == ASI_OK) {
        /* More fragments pending */
        return ASI_OK;
    }
    if (st != ASI_COMPLETE) {
        return st;
    }

    asi_memzero(out_event, sizeof(*out_event));
    out_event->subdev = asi_spi_device_to_subdev(wire_msg.device);
    out_event->flags = wire_msg.flags;

    /* Try decoding inner protocol message; if raw HID report, pass through */
    if (wire_msg.length >= 10u &&
        asi_spi_message_decode(ctx->crc_mode, wire_msg.data,
                               wire_msg.length, &proto) == ASI_OK) {
        out_event->msg_type = (proto.type == ASI_SPI_MSG_TYPE_HID_IN)
                                  ? (uint8_t)ASI_MSG_INPUT_REPORT
                                  : proto.type;
        out_event->report_id = proto.report;
        out_event->length = proto.payload_length;
        if (proto.payload_length > 0u) {
            asi_memcpy(out_event->payload, proto.payload, proto.payload_length);
        }
    } else {
        out_event->msg_type = (uint8_t)ASI_MSG_INPUT_REPORT;
        out_event->report_id = (wire_msg.length > 0u) ? wire_msg.data[0] : 0u;
        out_event->length = (uint16_t)wire_msg.length;
        if (wire_msg.length > 0u) {
            asi_memcpy(out_event->payload, wire_msg.data, wire_msg.length);
        }
    }

    return ASI_COMPLETE;
}

static asi_status_t spi_hid_v_send_tx(void *impl, asi_subdev_t subdev,
                                      uint8_t msg_type, const uint8_t *data,
                                      size_t len)
{
    asi_spi_hid_t *ctx = (asi_spi_hid_t *)impl;
    uint8_t msg_buf[ASI_SPI_PACKET_DATA_SIZE];
    uint8_t tx_pkt[ASI_SPI_PACKET_SIZE];
    uint8_t rx_pkt[ASI_SPI_PACKET_SIZE];
    uint8_t status_tx[ASI_SPI_WRITE_STATUS_SIZE];
    uint8_t status_rx[ASI_SPI_WRITE_STATUS_SIZE];
    size_t msg_len = 0u;
    uint8_t spi_dev;
    asi_status_t st;

    if (!ctx || (len > 0u && !data)) {
        return ASI_ERR_ARG;
    }
    if (!ctx->initialized) {
        return ASI_ERR_STATE;
    }
    if (len > ASI_SPI_PACKET_DATA_SIZE - 10u) {
        return ASI_ERR_LENGTH;
    }

    spi_dev = asi_spi_subdev_to_device(subdev);
    st = asi_spi_message_encode(ctx->crc_mode, msg_type,
                                (len > 0u) ? data[0] : 0u,
                                spi_dev, ++ctx->tx_seq,
                                (uint16_t)len, data, (uint16_t)len,
                                msg_buf, sizeof(msg_buf), &msg_len);
    if (st != ASI_OK) {
        return st;
    }

    st = asi_spi_packet_encode(ctx->crc_mode, ASI_SPI_PKT_WRITE, spi_dev,
                               0u, 0u, msg_buf, (uint16_t)msg_len, tx_pkt);
    if (st != ASI_OK) {
        return st;
    }

    asi_memzero(rx_pkt, sizeof(rx_pkt));
    st = ctx->bus.xfer(ctx->bus.ctx, tx_pkt, rx_pkt, ASI_SPI_PACKET_SIZE);
    if (st != ASI_OK) {
        return st;
    }

    /* Read 4-byte Apple SPI-HID write status ACK ({0xac, 0x27, 0x68, 0xd5}) */
    asi_memzero(status_tx, sizeof(status_tx));
    asi_memzero(status_rx, sizeof(status_rx));
    st = ctx->bus.xfer(ctx->bus.ctx, status_tx, status_rx,
                       ASI_SPI_WRITE_STATUS_SIZE);
    if (st != ASI_OK) {
        return st;
    }
    if (!asi_spi_write_status_valid(status_rx, sizeof(status_rx))) {
        return ASI_ERR_PROTO;
    }

    ctx->tx_packets++;
    return ASI_OK;
}

static asi_status_t spi_hid_v_ack_irq(void *impl, uint32_t *out_irq_status)
{
    asi_spi_hid_t *ctx = (asi_spi_hid_t *)impl;
    bool asserted = false;

    if (!ctx) {
        return ASI_ERR_ARG;
    }
    if (ctx->bus.irq_asserted) {
        asserted = ctx->bus.irq_asserted(ctx->bus.ctx);
    }
    if (ctx->bus.irq_ack) {
        ctx->bus.irq_ack(ctx->bus.ctx);
    }
    if (out_irq_status) {
        *out_irq_status = asserted ? 1u : 0u;
    }
    return ASI_OK;
}

static asi_status_t spi_hid_v_reset(void *impl)
{
    asi_spi_hid_t *ctx = (asi_spi_hid_t *)impl;

    if (!ctx) {
        return ASI_ERR_ARG;
    }
    asi_spi_reassembler_reset(&ctx->reassembler);
    if (ctx->bus.cs_reset) {
        ctx->bus.cs_reset(ctx->bus.ctx);
    }
    return ASI_OK;
}

static const asi_transport_ops_t k_spi_hid_ops = {
    .init    = spi_hid_v_init,
    .poll_rx = spi_hid_v_poll_rx,
    .send_tx = spi_hid_v_send_tx,
    .ack_irq = spi_hid_v_ack_irq,
    .reset   = spi_hid_v_reset
};

asi_status_t asi_spi_hid_transport_bind(asi_spi_hid_t *ctx,
                                        const asi_spi_bus_ops_t *bus_ops,
                                        asi_spi_crc_mode_t crc_mode,
                                        asi_transport_t *out_transport)
{
    if (!ctx || !bus_ops || !bus_ops->xfer || !out_transport) {
        return ASI_ERR_ARG;
    }
    asi_memzero(ctx, sizeof(*ctx));
    ctx->bus = *bus_ops;
    ctx->crc_mode = crc_mode;

    out_transport->kind = ASI_TRANSPORT_SPI_HID;
    out_transport->ops = &k_spi_hid_ops;
    out_transport->impl = ctx;
    return ASI_OK;
}

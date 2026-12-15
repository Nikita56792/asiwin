/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tier 1 Host Unit Test Suite — Multi-SoC AppleInput Driver Core
 *
 * Compiled with: clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asi_input_transport.h"
#include "asi_spi_hid.h"
#include "asi_dockchannel_mtp.h"
#include "asi_hid_ptp.h"
#include "asi_actuator_accel.h"

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            g_tests_failed++;                                                  \
            return;                                                            \
        }                                                                      \
    } while (0)

#define RUN_TEST(fn)                                                           \
    do {                                                                       \
        int before = g_tests_failed;                                           \
        g_tests_run++;                                                         \
        fn();                                                                  \
        if (g_tests_failed == before) {                                        \
            printf("[PASS] %s\n", #fn);                                        \
        } else {                                                               \
            printf("[FAIL] %s\n", #fn);                                        \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * Virtual SPI Bus Simulator (Transport A)
 * ========================================================================== */

typedef struct {
    uint8_t  rx_queue[4][ASI_SPI_PACKET_SIZE];
    size_t   rx_head;
    size_t   rx_count;
    uint8_t  last_tx[ASI_SPI_PACKET_SIZE];
    size_t   last_tx_len;
    uint8_t  next_status[ASI_SPI_WRITE_STATUS_SIZE];
    bool     irq_level;
    uint32_t irq_ack_count;
    uint32_t cs_reset_count;
} sim_spi_bus_t;

static asi_status_t sim_spi_xfer(void *ctx, const uint8_t *tx,
                                 uint8_t *rx, size_t len)
{
    sim_spi_bus_t *bus = (sim_spi_bus_t *)ctx;

    if (len == ASI_SPI_WRITE_STATUS_SIZE) {
        if (rx) {
            memcpy(rx, bus->next_status, ASI_SPI_WRITE_STATUS_SIZE);
        }
        return ASI_OK;
    }

    if (len == ASI_SPI_PACKET_SIZE) {
        if (tx && tx[0] == ASI_SPI_PKT_WRITE) {
            memcpy(bus->last_tx, tx, len);
            bus->last_tx_len = len;
            return ASI_OK;
        }
        if (rx) {
            if (bus->rx_count > 0u) {
                memcpy(rx, bus->rx_queue[bus->rx_head], len);
                bus->rx_head = (bus->rx_head + 1u) % 4u;
                bus->rx_count--;
                if (bus->rx_count == 0u) {
                    bus->irq_level = false;
                }
            } else {
                memset(rx, 0, len);
            }
        }
        return ASI_OK;
    }

    return ASI_ERR_LENGTH;
}

static bool sim_spi_irq_asserted(void *ctx)
{
    return ((sim_spi_bus_t *)ctx)->irq_level;
}

static void sim_spi_irq_ack(void *ctx)
{
    ((sim_spi_bus_t *)ctx)->irq_ack_count++;
}

static void sim_spi_cs_reset(void *ctx)
{
    ((sim_spi_bus_t *)ctx)->cs_reset_count++;
}

static void sim_spi_push_rx(sim_spi_bus_t *bus, const uint8_t pkt[ASI_SPI_PACKET_SIZE])
{
    size_t slot = (bus->rx_head + bus->rx_count) % 4u;
    memcpy(bus->rx_queue[slot], pkt, ASI_SPI_PACKET_SIZE);
    bus->rx_count++;
    bus->irq_level = true;
}

/* ==========================================================================
 * Virtual T6041 DockChannel (0x514B14000) + MTP ASC (0x514600000) MMIO Sim
 * ========================================================================== */

#define SIM_FIFO_CAP 4096u
#define SIM_MBOX_CAP 16u

typedef struct {
    uint64_t msg0;
    uint8_t  ep;
} sim_asc_msg_t;

typedef struct {
    /* DockChannel IRQ & Config */
    uint32_t irq_mask;
    uint32_t irq_flag;
    uint32_t tx_thresh;
    uint32_t rx_thresh;

    /* DockChannel RX/TX ring FIFOs */
    uint8_t  rx_fifo[SIM_FIFO_CAP];
    size_t   rx_head;
    size_t   rx_tail;
    size_t   rx_used;

    uint8_t  tx_fifo[SIM_FIFO_CAP];
    size_t   tx_head;
    size_t   tx_tail;
    size_t   tx_used;

    /* MTP ASC Mailbox (iop,ascwrap-v6 @ 0x514600000) */
    uint32_t      asc_cpu_ctrl;
    uint64_t      a2i_pending_msg0;
    sim_asc_msg_t a2i_q[SIM_MBOX_CAP];
    size_t        a2i_head;
    size_t        a2i_count;

    sim_asc_msg_t i2a_q[SIM_MBOX_CAP];
    size_t        i2a_head;
    size_t        i2a_count;
    uint64_t      i2a_latched_msg1;
} sim_t6041_hw_t;

static void sim_dc_push_rx_bytes(sim_t6041_hw_t *hw, const uint8_t *data, size_t len)
{
    for (size_t i = 0u; i < len && hw->rx_used < SIM_FIFO_CAP; ++i) {
        hw->rx_fifo[hw->rx_tail] = data[i];
        hw->rx_tail = (hw->rx_tail + 1u) % SIM_FIFO_CAP;
        hw->rx_used++;
    }
    if (hw->rx_used >= (hw->rx_thresh ? hw->rx_thresh : 1u)) {
        hw->irq_flag |= ASI_DC_IRQ_RX;
    }
}

static uint8_t sim_dc_pop_rx_byte(sim_t6041_hw_t *hw, bool *valid)
{
    if (hw->rx_used == 0u) {
        *valid = false;
        return 0u;
    }
    uint8_t b = hw->rx_fifo[hw->rx_head];
    hw->rx_head = (hw->rx_head + 1u) % SIM_FIFO_CAP;
    hw->rx_used--;
    *valid = true;
    return b;
}

static void sim_dc_push_tx_byte(sim_t6041_hw_t *hw, uint8_t b)
{
    if (hw->tx_used < SIM_FIFO_CAP) {
        hw->tx_fifo[hw->tx_tail] = b;
        hw->tx_tail = (hw->tx_tail + 1u) % SIM_FIFO_CAP;
        hw->tx_used++;
    }
}

static size_t sim_dc_drain_tx_bytes(sim_t6041_hw_t *hw, uint8_t *out, size_t cap)
{
    size_t n = 0u;
    while (n < cap && hw->tx_used > 0u) {
        out[n++] = hw->tx_fifo[hw->tx_head];
        hw->tx_head = (hw->tx_head + 1u) % SIM_FIFO_CAP;
        hw->tx_used--;
    }
    return n;
}

static void sim_asc_iop_send(sim_t6041_hw_t *hw, uint8_t ep, uint64_t msg0)
{
    if (hw->i2a_count < SIM_MBOX_CAP) {
        size_t slot = (hw->i2a_head + hw->i2a_count) % SIM_MBOX_CAP;
        hw->i2a_q[slot].ep = ep;
        hw->i2a_q[slot].msg0 = msg0;
        hw->i2a_count++;
    }
}

static bool sim_asc_iop_recv(sim_t6041_hw_t *hw, uint8_t *ep, uint64_t *msg0)
{
    if (hw->a2i_count == 0u) {
        return false;
    }
    *ep   = hw->a2i_q[hw->a2i_head].ep;
    *msg0 = hw->a2i_q[hw->a2i_head].msg0;
    hw->a2i_head = (hw->a2i_head + 1u) % SIM_MBOX_CAP;
    hw->a2i_count--;
    return true;
}

static uint32_t sim_mmio_read32(void *ctx, uint64_t addr)
{
    sim_t6041_hw_t *hw = (sim_t6041_hw_t *)ctx;
    uint64_t asc_mbox = ASI_T6041_MTP_ASC_BASE + ASI_T6041_MTP_ASC_MBOX_OFFSET;

    /* DockChannel IRQ aperture @ 0x514B14000 (reg[1]) */
    if (addr == ASI_T6041_DC_MTP_IRQ_BASE + ASI_DC_IRQ_MASK) {
        return hw->irq_mask;
    }
    if (addr == ASI_T6041_DC_MTP_IRQ_BASE + ASI_DC_IRQ_FLAG) {
        return hw->irq_flag;
    }

    /* DockChannel CFG aperture @ 0x514B30000 (reg[2]) */
    if (addr == ASI_T6041_DC_MTP_CFG_BASE + ASI_DC_CFG_TX_THRESH) {
        return hw->tx_thresh;
    }
    if (addr == ASI_T6041_DC_MTP_CFG_BASE + ASI_DC_CFG_RX_THRESH) {
        return hw->rx_thresh;
    }

    /* DockChannel DATA aperture @ 0x514B34000 (reg[3]) */
    if (addr == ASI_T6041_DC_MTP_DATA_BASE + ASI_DC_DATA_RX_COUNT) {
        return (uint32_t)hw->rx_used;
    }
    if (addr == ASI_T6041_DC_MTP_DATA_BASE + ASI_DC_DATA_TX_FREE) {
        return (uint32_t)(SIM_FIFO_CAP - hw->tx_used);
    }
    if (addr == ASI_T6041_DC_MTP_DATA_BASE + ASI_DC_DATA_RX8) {
        bool valid = false;
        uint8_t b = sim_dc_pop_rx_byte(hw, &valid);
        return valid ? (((uint32_t)b << 8) | ASI_DC_RX8_VALID_BIT) : 0u;
    }
    if (addr == ASI_T6041_DC_MTP_DATA_BASE + ASI_DC_DATA_RX32) {
        uint8_t tmp[4] = {0};
        for (int i = 0; i < 4; ++i) {
            bool valid = false;
            tmp[i] = sim_dc_pop_rx_byte(hw, &valid);
        }
        return asi_get_le32(tmp);
    }

    /* MTP ASC @ 0x514600000 */
    if (addr == ASI_T6041_MTP_ASC_BASE + ASI_ASC_CPU_CONTROL) {
        return hw->asc_cpu_ctrl;
    }
    if (addr == asc_mbox + ASI_ASC_MBOX_A2I_CONTROL) {
        uint32_t v = 0u;
        if (hw->a2i_count >= SIM_MBOX_CAP) {
            v |= ASI_ASC_MBOX_CTRL_FULL;
        }
        if (hw->a2i_count == 0u) {
            v |= ASI_ASC_MBOX_CTRL_EMPTY;
        }
        return v;
    }
    if (addr == asc_mbox + ASI_ASC_MBOX_I2A_CONTROL) {
        uint32_t v = 0u;
        if (hw->i2a_count >= SIM_MBOX_CAP) {
            v |= ASI_ASC_MBOX_CTRL_FULL;
        }
        if (hw->i2a_count == 0u) {
            v |= ASI_ASC_MBOX_CTRL_EMPTY;
        }
        return v;
    }

    return 0u;
}

static void sim_mmio_write32(void *ctx, uint64_t addr, uint32_t val)
{
    sim_t6041_hw_t *hw = (sim_t6041_hw_t *)ctx;

    if (addr == ASI_T6041_DC_MTP_IRQ_BASE + ASI_DC_IRQ_MASK) {
        hw->irq_mask = val;
        return;
    }
    if (addr == ASI_T6041_DC_MTP_IRQ_BASE + ASI_DC_IRQ_FLAG) {
        /* Write-1-to-clear */
        hw->irq_flag &= ~val;
        return;
    }
    if (addr == ASI_T6041_DC_MTP_CFG_BASE + ASI_DC_CFG_TX_THRESH) {
        hw->tx_thresh = val;
        return;
    }
    if (addr == ASI_T6041_DC_MTP_CFG_BASE + ASI_DC_CFG_RX_THRESH) {
        hw->rx_thresh = val;
        return;
    }
    if (addr == ASI_T6041_DC_MTP_DATA_BASE + ASI_DC_DATA_TX8) {
        sim_dc_push_tx_byte(hw, (uint8_t)(val & 0xFFu));
        return;
    }
    if (addr == ASI_T6041_DC_MTP_DATA_BASE + ASI_DC_DATA_TX32) {
        uint8_t tmp[4];
        asi_put_le32(tmp, val);
        for (int i = 0; i < 4; ++i) {
            sim_dc_push_tx_byte(hw, tmp[i]);
        }
        return;
    }
    if (addr == ASI_T6041_MTP_ASC_BASE + ASI_ASC_CPU_CONTROL) {
        hw->asc_cpu_ctrl = val;
        return;
    }
}

static uint64_t sim_mmio_read64(void *ctx, uint64_t addr)
{
    sim_t6041_hw_t *hw = (sim_t6041_hw_t *)ctx;
    uint64_t asc_mbox = ASI_T6041_MTP_ASC_BASE + ASI_T6041_MTP_ASC_MBOX_OFFSET;

    if (addr == asc_mbox + ASI_ASC_MBOX_I2A_RECV0) {
        if (hw->i2a_count == 0u) {
            return 0u;
        }
        uint64_t m0 = hw->i2a_q[hw->i2a_head].msg0;
        hw->i2a_latched_msg1 = hw->i2a_q[hw->i2a_head].ep;
        hw->i2a_head = (hw->i2a_head + 1u) % SIM_MBOX_CAP;
        hw->i2a_count--;
        return m0;
    }
    if (addr == asc_mbox + ASI_ASC_MBOX_I2A_RECV1) {
        return hw->i2a_latched_msg1;
    }
    return 0u;
}

static void sim_mmio_write64(void *ctx, uint64_t addr, uint64_t val)
{
    sim_t6041_hw_t *hw = (sim_t6041_hw_t *)ctx;
    uint64_t asc_mbox = ASI_T6041_MTP_ASC_BASE + ASI_T6041_MTP_ASC_MBOX_OFFSET;

    if (addr == asc_mbox + ASI_ASC_MBOX_A2I_SEND0) {
        hw->a2i_pending_msg0 = val;
        return;
    }
    if (addr == asc_mbox + ASI_ASC_MBOX_A2I_SEND1) {
        if (hw->a2i_count < SIM_MBOX_CAP) {
            size_t slot = (hw->a2i_head + hw->a2i_count) % SIM_MBOX_CAP;
            hw->a2i_q[slot].msg0 = hw->a2i_pending_msg0;
            hw->a2i_q[slot].ep   = (uint8_t)(val & 0xFFu);
            hw->a2i_count++;
        }
        return;
    }
}

/* ==========================================================================
 * Test 1: CRC16-CCITT, CRC16-USB & SPI-HID Packet Encode/Decode/Rejection
 * ========================================================================== */

static void test_spi_crc16_and_packet_codec(void)
{
    const char *check_vec = "123456789";
    uint16_t ccitt = asi_crc16_ccitt(0xFFFFu, check_vec, 9u);
    CHECK(ccitt == 0x29B1u);

    /* Write status ACK validation */
    const uint8_t good_ack[4] = { 0xACu, 0x27u, 0x68u, 0xD5u };
    const uint8_t bad_ack[4]  = { 0xACu, 0x27u, 0x68u, 0xD4u };
    CHECK(asi_spi_write_status_valid(good_ack, 4u));
    CHECK(!asi_spi_write_status_valid(bad_ack, 4u));
    CHECK(!asi_spi_write_status_valid(good_ack, 3u));

    /* Test packet encode/decode round-trip in both CCITT and USB modes */
    const asi_spi_crc_mode_t modes[2] = { ASI_SPI_CRC_CCITT, ASI_SPI_CRC_USB };
    for (int m = 0; m < 2; ++m) {
        uint8_t payload[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
        uint8_t raw[ASI_SPI_PACKET_SIZE];
        asi_spi_packet_view_t view;

        CHECK(asi_spi_packet_encode(modes[m], ASI_SPI_PKT_READ, ASI_SPI_DEV_KEYBOARD,
                                    0u, 0u, payload, sizeof(payload), raw) == ASI_OK);
        CHECK(asi_spi_packet_decode(modes[m], raw, &view) == ASI_OK);
        CHECK(view.flags == ASI_SPI_PKT_READ);
        CHECK(view.device == ASI_SPI_DEV_KEYBOARD);
        CHECK(view.offset == 0u);
        CHECK(view.remaining == 0u);
        CHECK(view.length == sizeof(payload));
        CHECK(memcmp(view.data, payload, sizeof(payload)) == 0);

        /* Corrupt payload byte -> CRC rejection */
        raw[10] ^= 0x01u;
        CHECK(asi_spi_packet_decode(modes[m], raw, &view) == ASI_ERR_CRC);
        raw[10] ^= 0x01u;

        /* Corrupt CRC byte -> CRC rejection */
        raw[ASI_SPI_PACKET_SIZE - 1u] ^= 0x80u;
        CHECK(asi_spi_packet_decode(modes[m], raw, &view) == ASI_ERR_CRC);

        /* Oversized length field with valid CRC -> length rejection */
        raw[ASI_SPI_PACKET_SIZE - 1u] ^= 0x80u;
        asi_put_le16(raw + 6u, ASI_SPI_PACKET_DATA_SIZE + 1u);
        asi_put_le16(raw + ASI_SPI_PACKET_SIZE - 2u,
                     asi_spi_crc16(modes[m], raw, ASI_SPI_PACKET_SIZE - 2u));
        CHECK(asi_spi_packet_decode(modes[m], raw, &view) == ASI_ERR_LENGTH);
    }
}

/* ==========================================================================
 * Test 2: SPI-HID Multi-Packet Reassembly & Transport Vtable
 * ========================================================================== */

static void test_spi_reassembly_and_vtable(void)
{
    uint8_t big_payload[420];
    for (size_t i = 0u; i < sizeof(big_payload); ++i) {
        big_payload[i] = (uint8_t)(i * 7u + 3u);
    }

    asi_spi_reassembler_t reasm;
    asi_spi_reassembler_reset(&reasm);
    asi_spi_message_view_t msg_view;

    /* Fragment 1: 200 bytes, remaining 220 */
    uint8_t raw1[ASI_SPI_PACKET_SIZE], raw2[ASI_SPI_PACKET_SIZE], raw3[ASI_SPI_PACKET_SIZE];
    asi_spi_packet_view_t p1, p2, p3;
    CHECK(asi_spi_packet_encode(ASI_SPI_CRC_CCITT, ASI_SPI_PKT_READ, ASI_SPI_DEV_TRACKPAD,
                                0u, 220u, big_payload, 200u, raw1) == ASI_OK);
    CHECK(asi_spi_packet_encode(ASI_SPI_CRC_CCITT, ASI_SPI_PKT_READ, ASI_SPI_DEV_TRACKPAD,
                                200u, 20u, big_payload + 200u, 200u, raw2) == ASI_OK);
    CHECK(asi_spi_packet_encode(ASI_SPI_CRC_CCITT, ASI_SPI_PKT_READ, ASI_SPI_DEV_TRACKPAD,
                                400u, 0u, big_payload + 400u, 20u, raw3) == ASI_OK);

    CHECK(asi_spi_packet_decode(ASI_SPI_CRC_CCITT, raw1, &p1) == ASI_OK);
    CHECK(asi_spi_packet_decode(ASI_SPI_CRC_CCITT, raw2, &p2) == ASI_OK);
    CHECK(asi_spi_packet_decode(ASI_SPI_CRC_CCITT, raw3, &p3) == ASI_OK);

    /* Out-of-order push fails cleanly */
    CHECK(asi_spi_reassembler_push(&reasm, &p2, &msg_view) == ASI_ERR_SEQ);

    /* Proper 3-fragment push completes */
    CHECK(asi_spi_reassembler_push(&reasm, &p1, &msg_view) == ASI_OK);
    CHECK(asi_spi_reassembler_push(&reasm, &p2, &msg_view) == ASI_OK);
    CHECK(asi_spi_reassembler_push(&reasm, &p3, &msg_view) == ASI_COMPLETE);
    CHECK(msg_view.device == ASI_SPI_DEV_TRACKPAD);
    CHECK(msg_view.length == sizeof(big_payload));
    CHECK(memcmp(msg_view.data, big_payload, sizeof(big_payload)) == 0);

    /* Test unified SPI-HID transport vtable */
    sim_spi_bus_t bus;
    memset(&bus, 0, sizeof(bus));
    bus.next_status[0] = 0xACu;
    bus.next_status[1] = 0x27u;
    bus.next_status[2] = 0x68u;
    bus.next_status[3] = 0xD5u;

    asi_spi_bus_ops_t ops = {
        .xfer         = sim_spi_xfer,
        .irq_asserted = sim_spi_irq_asserted,
        .irq_ack      = sim_spi_irq_ack,
        .cs_reset     = sim_spi_cs_reset,
        .ctx          = &bus
    };
    asi_spi_hid_t spi_impl;
    asi_transport_t transport;

    CHECK(asi_spi_hid_transport_bind(&spi_impl, &ops, ASI_SPI_CRC_USB, &transport) == ASI_OK);
    CHECK(asi_transport_init(&transport) == ASI_OK);
    CHECK(bus.cs_reset_count == 1u);

    /* Send TX command -> verified by ACK */
    uint8_t cmd[2] = { 0x02u, 0x01u };
    CHECK(asi_transport_send_tx(&transport, ASI_SUBDEV_TRACKPAD,
                                ASI_SPI_MSG_TYPE_SET_FEAT, cmd, sizeof(cmd)) == ASI_OK);
    CHECK(spi_impl.tx_packets == 1u);

    /* Bad ACK -> ASI_ERR_PROTO */
    bus.next_status[3] = 0x00u;
    CHECK(asi_transport_send_tx(&transport, ASI_SUBDEV_TRACKPAD,
                                ASI_SPI_MSG_TYPE_SET_FEAT, cmd, sizeof(cmd)) == ASI_ERR_PROTO);

    /* Push keyboard report packet into simulated SPI RX queue */
    uint8_t kbd_raw[8] = { ASI_HID_MOD_LCTRL, 0x00u, ASI_HID_KEY_A, 0, 0, 0, 0, 0 };
    uint8_t inner_msg[32];
    size_t inner_len = 0u;
    uint8_t wire_pkt[ASI_SPI_PACKET_SIZE];
    CHECK(asi_spi_message_encode(ASI_SPI_CRC_USB, ASI_SPI_MSG_TYPE_HID_IN, 0x01u,
                                 ASI_SPI_DEV_KEYBOARD, 1u, 8u,
                                 kbd_raw, sizeof(kbd_raw),
                                 inner_msg, sizeof(inner_msg), &inner_len) == ASI_OK);
    CHECK(asi_spi_packet_encode(ASI_SPI_CRC_USB, ASI_SPI_PKT_READ, ASI_SPI_DEV_KEYBOARD,
                                0u, 0u, inner_msg, (uint16_t)inner_len, wire_pkt) == ASI_OK);
    sim_spi_push_rx(&bus, wire_pkt);

    uint32_t irq_st = 0u;
    CHECK(asi_transport_ack_irq(&transport, &irq_st) == ASI_OK);
    CHECK(irq_st == 1u);
    CHECK(bus.irq_ack_count == 1u);

    asi_rx_event_t ev;
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(ev.subdev == ASI_SUBDEV_KEYBOARD);
    CHECK(ev.msg_type == ASI_MSG_INPUT_REPORT);
    CHECK(ev.length == sizeof(kbd_raw));
    CHECK(memcmp(ev.payload, kbd_raw, sizeof(kbd_raw)) == 0);
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_ERR_EMPTY);

    /* Trackpad init request builders produce valid decodable packets */
    uint8_t tp_dim_pkt[ASI_SPI_PACKET_SIZE];
    uint8_t tp_mt_pkt[ASI_SPI_PACKET_SIZE];
    asi_spi_packet_view_t tp_view;
    CHECK(asi_spi_encode_trackpad_dim_req(ASI_SPI_CRC_USB, 7u, tp_dim_pkt) == ASI_OK);
    CHECK(asi_spi_packet_decode(ASI_SPI_CRC_USB, tp_dim_pkt, &tp_view) == ASI_OK);
    CHECK(tp_view.device == ASI_SPI_DEV_TRACKPAD);
    CHECK(asi_spi_encode_trackpad_mt_enable(ASI_SPI_CRC_USB, 8u, tp_mt_pkt) == ASI_OK);
    CHECK(asi_spi_packet_decode(ASI_SPI_CRC_USB, tp_mt_pkt, &tp_view) == ASI_OK);
    CHECK(tp_view.device == ASI_SPI_DEV_TRACKPAD);
}

/* ==========================================================================
 * Test 3: DockChannel (0x514B14000) MMIO FIFO + RTKit MTP Bring-Up
 * ========================================================================== */

static void test_dockchannel_mmio_and_rtkit(void)
{
    sim_t6041_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    asi_mmio_ops_t mmio = {
        .read32  = sim_mmio_read32,
        .write32 = sim_mmio_write32,
        .read64  = sim_mmio_read64,
        .write64 = sim_mmio_write64,
        .ctx     = &hw
    };
    asi_dockchannel_cfg_t cfg;
    asi_dockchannel_cfg_t6041_defaults(&cfg, &mmio);
    CHECK(cfg.irq_base        == 0x514B14000ULL);
    CHECK(cfg.cfg_base        == 0x514B30000ULL);
    CHECK(cfg.data_base       == 0x514B34000ULL);
    CHECK(cfg.asc_base        == 0x514600000ULL);
    CHECK(cfg.asc_mbox_offset == 0x8000ULL);

    asi_dockchannel_mtp_t dc;
    asi_transport_t transport;
    CHECK(asi_dockchannel_mtp_transport_bind(&dc, &cfg, &transport) == ASI_OK);
    CHECK(asi_transport_init(&transport) == ASI_OK);

    /* Verify DockChannel IRQ mask & FIFO thresholds programmed */
    CHECK(hw.irq_mask == ASI_DC_IRQ_RX);
    CHECK(hw.rx_thresh == 1u);
    CHECK(hw.tx_thresh == 4u);

    /* Verify ASC CPU started and IOP_PWR_STATE(INIT) was sent */
    CHECK((hw.asc_cpu_ctrl & ASI_ASC_CPU_CONTROL_START) != 0u);
    CHECK(dc.rtkit.state == ASI_RTKIT_STATE_WAIT_HELLO);

    uint8_t ep = 0u;
    uint64_t msg0 = 0u;
    CHECK(sim_asc_iop_recv(&hw, &ep, &msg0));
    CHECK(ep == ASI_RTKIT_EP_MGMT);
    CHECK(((msg0 >> ASI_RTKIT_MGMT_TYPE_SHIFT) & 0xFFu) == ASI_RTKIT_MGMT_IOP_PWR_STATE);
    CHECK((msg0 & 0xFFFFu) == ASI_RTKIT_PWR_INIT);

    /* Step 1: IOP sends HELLO (v11..v12) -> AP replies HELLO_ACK(v12) */
    uint64_t hello = ((uint64_t)ASI_RTKIT_MGMT_HELLO << ASI_RTKIT_MGMT_TYPE_SHIFT)
                   | (11ULL) | (12ULL << 16);
    sim_asc_iop_send(&hw, ASI_RTKIT_EP_MGMT, hello);
    CHECK(asi_rtkit_mtp_step(&dc) == ASI_OK);
    CHECK(dc.rtkit.state == ASI_RTKIT_STATE_WAIT_EPMAP);
    CHECK(dc.rtkit.negotiated_ver == 12u);

    CHECK(sim_asc_iop_recv(&hw, &ep, &msg0));
    CHECK(((msg0 >> ASI_RTKIT_MGMT_TYPE_SHIFT) & 0xFFu) == ASI_RTKIT_MGMT_HELLO_ACK);
    CHECK((msg0 & 0xFFFFu) == 12u);

    /* Step 2: IOP sends EPMAP base 0 (sys eps) + base 1 (MTP app ep 0x20, DONE) */
    uint64_t epmap0 = ((uint64_t)ASI_RTKIT_MGMT_EPMAP << ASI_RTKIT_MGMT_TYPE_SHIFT)
                    | (0ULL << 32) | ((1ULL << ASI_RTKIT_EP_CRASHLOG) | (1ULL << ASI_RTKIT_EP_SYSLOG));
    uint64_t epmap1 = ((uint64_t)ASI_RTKIT_MGMT_EPMAP << ASI_RTKIT_MGMT_TYPE_SHIFT)
                    | ASI_RTKIT_EPMAP_DONE | (1ULL << 32) | (1ULL << 0); /* ep 32 = 0x20 */
    sim_asc_iop_send(&hw, ASI_RTKIT_EP_MGMT, epmap0);
    sim_asc_iop_send(&hw, ASI_RTKIT_EP_MGMT, epmap1);

    CHECK(asi_rtkit_mtp_step(&dc) == ASI_OK);
    CHECK(dc.rtkit.state == ASI_RTKIT_STATE_WAIT_EPMAP);
    CHECK(asi_rtkit_mtp_step(&dc) == ASI_OK);
    CHECK(dc.rtkit.state == ASI_RTKIT_STATE_START_EPS);

    /* Drain the 2 EPMAP_REPLYs */
    CHECK(sim_asc_iop_recv(&hw, &ep, &msg0));
    CHECK(sim_asc_iop_recv(&hw, &ep, &msg0));

    /* Step 3: START_EPS sends START_EP for crashlog, syslog, MTP 0x20 + IOP_PWR_ON */
    CHECK(asi_rtkit_mtp_step(&dc) == ASI_OK);
    CHECK(dc.rtkit.state == ASI_RTKIT_STATE_WAIT_IOP_PWR);

    bool saw_mtp_start = false;
    bool saw_pwr_on = false;
    while (sim_asc_iop_recv(&hw, &ep, &msg0)) {
        uint8_t t = (uint8_t)((msg0 >> ASI_RTKIT_MGMT_TYPE_SHIFT) & 0xFFu);
        if (t == ASI_RTKIT_MGMT_START_EP && ((msg0 >> 32) & 0xFFu) == ASI_RTKIT_EP_MTP_DEFAULT) {
            saw_mtp_start = true;
        }
        if (t == ASI_RTKIT_MGMT_IOP_PWR_STATE && (msg0 & 0xFFFFu) == ASI_RTKIT_PWR_ON) {
            saw_pwr_on = true;
        }
    }
    CHECK(saw_mtp_start);
    CHECK(saw_pwr_on);

    /* Step 4: IOP sends IOP_PWR_ACK(ON) -> READY */
    uint64_t pwr_ack = ((uint64_t)ASI_RTKIT_MGMT_IOP_PWR_ACK << ASI_RTKIT_MGMT_TYPE_SHIFT)
                     | ASI_RTKIT_PWR_ON;
    sim_asc_iop_send(&hw, ASI_RTKIT_EP_MGMT, pwr_ack);
    CHECK(asi_rtkit_mtp_step(&dc) == ASI_COMPLETE);
    CHECK(asi_rtkit_mtp_is_ready(&dc));

    /* Verify TX FIFO write + wire decode */
    const uint8_t stm_cmd[3] = { 0x10u, 0x02u, 0xFFu };
    CHECK(asi_transport_send_tx(&transport, ASI_SUBDEV_STM, ASI_MSG_OUTPUT_REPORT,
                                stm_cmd, sizeof(stm_cmd)) == ASI_OK);
    uint8_t tx_wire[64];
    size_t tx_n = sim_dc_drain_tx_bytes(&hw, tx_wire, sizeof(tx_wire));
    CHECK(tx_n == ASI_DCHID_HDR_SIZE + sizeof(stm_cmd) + ASI_DCHID_CRC_SIZE);

    asi_dchid_hdr_t decoded_hdr;
    const uint8_t *decoded_pl = NULL;
    CHECK(asi_dchid_packet_decode(tx_wire, tx_n, &decoded_hdr, &decoded_pl) == ASI_OK);
    CHECK(decoded_hdr.subdev == ASI_DCHID_SUBDEV_STM);
    CHECK(decoded_hdr.length == sizeof(stm_cmd));
    CHECK(memcmp(decoded_pl, stm_cmd, sizeof(stm_cmd)) == 0);
}

/* ==========================================================================
 * Test 4: DockChannel Multi-Packet Burst, Partial Streaming, Corruption & Demux
 * ========================================================================== */

static void test_dockchannel_multipacket_demux(void)
{
    sim_t6041_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    asi_mmio_ops_t mmio = {
        .read32  = sim_mmio_read32,
        .write32 = sim_mmio_write32,
        .read64  = sim_mmio_read64,
        .write64 = sim_mmio_write64,
        .ctx     = &hw
    };
    asi_dockchannel_cfg_t cfg;
    asi_dockchannel_cfg_t6041_defaults(&cfg, &mmio);
    cfg.asc_base = 0u; /* Firmware already booted RTKit */

    asi_dockchannel_mtp_t dc;
    asi_transport_t transport;
    CHECK(asi_dockchannel_mtp_transport_bind(&dc, &cfg, &transport) == ASI_OK);
    CHECK(asi_transport_init(&transport) == ASI_OK);
    CHECK(asi_rtkit_mtp_is_ready(&dc));

    /* Build 3 packets: Keyboard, STM, and a corrupted packet followed by valid Trackpad */
    uint8_t pkt_kbd[64], pkt_stm[64], pkt_bad[64], pkt_tp[64];
    size_t len_kbd = 0u, len_stm = 0u, len_bad = 0u, len_tp = 0u;

    uint8_t kbd_pl[8] = { ASI_HID_MOD_LSHIFT, 0u, ASI_HID_KEY_A, 0, 0, 0, 0, 0 };
    uint8_t stm_pl[4] = { 0xAAu, 0xBBu, 0xCCu, 0xDDu };
    uint8_t tp_pl[16];
    memset(tp_pl, 0, sizeof(tp_pl));
    tp_pl[0] = 0x02u; /* report id */
    tp_pl[1] = 0x01u; /* button */
    tp_pl[2] = 0x00u; /* 0 contacts */

    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_KEYBOARD, ASI_MSG_INPUT_REPORT, 1u,
                                  ASI_DCHID_FLAG_BOOT_PROTO, 1u,
                                  kbd_pl, sizeof(kbd_pl), pkt_kbd, sizeof(pkt_kbd), &len_kbd) == ASI_OK);
    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_STM, ASI_MSG_MGMT, 0x10u,
                                  0u, 2u,
                                  stm_pl, sizeof(stm_pl), pkt_stm, sizeof(pkt_stm), &len_stm) == ASI_OK);
    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_KEYBOARD, ASI_MSG_INPUT_REPORT, 1u,
                                  0u, 3u,
                                  kbd_pl, sizeof(kbd_pl), pkt_bad, sizeof(pkt_bad), &len_bad) == ASI_OK);
    pkt_bad[ASI_DCHID_HDR_SIZE + 2u] ^= 0xFFu; /* Corrupt payload */

    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_TRACKPAD, ASI_MSG_INPUT_REPORT, 2u,
                                  ASI_DCHID_FLAG_MULTITOUCH, 4u,
                                  tp_pl, sizeof(tp_pl), pkt_tp, sizeof(pkt_tp), &len_tp) == ASI_OK);

    /* Inject 3 garbage resync bytes + first half of pkt_kbd */
    const uint8_t noise[3] = { 0xFFu, 0x00u, 0x43u };
    sim_dc_push_rx_bytes(&hw, noise, sizeof(noise));
    sim_dc_push_rx_bytes(&hw, pkt_kbd, 11u);

    uint32_t irq_flags = 0u;
    CHECK(asi_transport_ack_irq(&transport, &irq_flags) == ASI_OK);
    CHECK((irq_flags & ASI_DC_IRQ_RX) != 0u);
    CHECK(hw.irq_flag == 0u); /* W1C verified */

    /* Partial stream returns ASI_OK (more bytes needed) */
    asi_rx_event_t ev;
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_OK);

    /* Now push rest of pkt_kbd + pkt_stm + pkt_bad + pkt_tp back-to-back */
    sim_dc_push_rx_bytes(&hw, pkt_kbd + 11u, len_kbd - 11u);
    sim_dc_push_rx_bytes(&hw, pkt_stm, len_stm);
    sim_dc_push_rx_bytes(&hw, pkt_bad, len_bad);
    sim_dc_push_rx_bytes(&hw, pkt_tp, len_tp);

    /* 1. Keyboard packet */
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(ev.subdev == ASI_SUBDEV_KEYBOARD);
    CHECK(ev.length == sizeof(kbd_pl));
    CHECK(memcmp(ev.payload, kbd_pl, sizeof(kbd_pl)) == 0);

    /* 2. STM packet */
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(ev.subdev == ASI_SUBDEV_STM);
    CHECK(ev.length == sizeof(stm_pl));
    CHECK(memcmp(ev.payload, stm_pl, sizeof(stm_pl)) == 0);

    /* 3. Corrupted packet rejected with ASI_ERR_CRC */
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_ERR_CRC);
    CHECK(dc.crc_errors == 1u);

    /* 4. Subsequent valid Trackpad packet recovered cleanly */
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(ev.subdev == ASI_SUBDEV_TRACKPAD);
    CHECK(ev.length == sizeof(tp_pl));
    CHECK(memcmp(ev.payload, tp_pl, sizeof(tp_pl)) == 0);

    /* FIFO now empty */
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_ERR_EMPTY);
    CHECK(dc.rx_packets == 3u);
    CHECK(dc.resync_count >= 3u);
}

/* ==========================================================================
 * Test 5: Keyboard Keypress -> Windows HID Usage Translation
 * ========================================================================== */

static void test_keyboard_hid_translation(void)
{
    size_t desc_len = 0u;
    const uint8_t *desc = asi_hid_kbd_get_descriptor(&desc_len);
    CHECK(desc != NULL && desc_len == ASI_KBD_DESCRIPTOR_SIZE);
    CHECK(desc[0] == 0x05u && desc[1] == 0x01u); /* Generic Desktop */
    CHECK(desc[2] == 0x09u && desc[3] == 0x06u); /* Keyboard */

    asi_kbd_state_t kbd;
    asi_kbd_state_init(&kbd);
    uint8_t hid_rep[ASI_KBD_HID_REPORT_SIZE];

    /* 8-byte boot keyboard keypress: Ctrl+Shift+A */
    uint8_t raw_boot[8] = {
        ASI_HID_MOD_LCTRL | ASI_HID_MOD_LSHIFT, 0xFFu,
        ASI_HID_KEY_A, 0, 0, 0, 0, 0
    };
    CHECK(asi_hid_kbd_translate(&kbd, raw_boot, sizeof(raw_boot), hid_rep) == ASI_OK);
    CHECK(hid_rep[0] == ASI_KBD_REPORT_ID);
    CHECK(hid_rep[1] == (ASI_HID_MOD_LCTRL | ASI_HID_MOD_LSHIFT));
    CHECK(hid_rep[2] == 0u); /* Reserved sanitized to 0 */
    CHECK(hid_rep[3] == ASI_HID_KEY_A);

    /* Phantom rollover preserves previous valid keys */
    uint8_t raw_err[8] = { ASI_HID_MOD_LCTRL, 0u, 1, 1, 1, 1, 1, 1 };
    CHECK(asi_hid_kbd_translate(&kbd, raw_err, sizeof(raw_err), hid_rep) == ASI_OK);
    CHECK(hid_rep[3] == ASI_HID_KEY_A);

    /* Apple 10-byte report with Fn held: Fn+Backspace -> Delete, Fn+Up -> PageUp */
    uint8_t raw_fn[10] = {
        ASI_KBD_REPORT_ID, 0u, 0u,
        ASI_HID_KEY_BACKSPACE, ASI_HID_KEY_UP, ASI_HID_KEY_LEFT,
        ASI_HID_KEY_RIGHT, ASI_HID_KEY_DOWN, 0u,
        0x01u /* Fn held */
    };
    CHECK(asi_hid_kbd_translate(&kbd, raw_fn, sizeof(raw_fn), hid_rep) == ASI_OK);
    CHECK(hid_rep[3] == ASI_HID_KEY_DELETE);
    CHECK(hid_rep[4] == ASI_HID_KEY_PAGE_UP);
    CHECK(hid_rep[5] == ASI_HID_KEY_HOME);
    CHECK(hid_rep[6] == ASI_HID_KEY_END);
    CHECK(hid_rep[7] == ASI_HID_KEY_PAGE_DOWN);

    /* LED output report parsing */
    uint8_t led_out[2] = { ASI_KBD_REPORT_ID, ASI_HID_LED_CAPS_LOCK | ASI_HID_LED_NUM_LOCK };
    uint8_t leds = 0u;
    CHECK(asi_hid_kbd_parse_leds(&kbd, led_out, sizeof(led_out), &leds) == ASI_OK);
    CHECK(leds == (ASI_HID_LED_CAPS_LOCK | ASI_HID_LED_NUM_LOCK));
    CHECK(kbd.led_state == leds);
}

/* ==========================================================================
 * Test 6: 5-Finger Multitouch -> Windows 11 Precision Touchpad (PTP) & Clamping
 * ========================================================================== */

static void write_contact_record(uint8_t *dst, int16_t x, int16_t y, uint16_t major)
{
    memset(dst, 0, ASI_APPLE_MT_CONTACT_STRIDE);
    asi_put_le16(dst + 2u, (uint16_t)x);
    asi_put_le16(dst + 4u, (uint16_t)y);
    asi_put_le16(dst + ASI_APPLE_MT_TOUCH_MAJOR_OFF, major);
}

static void test_ptp_5finger_multitouch_and_features(void)
{
    /* 1. Dimensions & Windows 11 PTP Descriptor Patching */
    asi_trackpad_dims_t dims;
    asi_trackpad_axes_t axes;
    asi_trackpad_dims_mac16_5_defaults(&dims);
    CHECK(asi_trackpad_axes_from_dims(&dims, &axes) == ASI_OK);
    CHECK(axes.x.logical_min == -7200 && axes.x.logical_max == 7200);
    CHECK(axes.y.logical_min == -200 && axes.y.logical_max == 9200);
    CHECK(axes.x.unit == 0x13u && axes.x.unit_exponent == -2);

    uint8_t ptp_desc[ASI_PTP_DESCRIPTOR_SIZE];
    size_t desc_len = 0u;
    CHECK(asi_ptp_build_descriptor(&axes, ptp_desc, sizeof(ptp_desc), &desc_len) == ASI_OK);
    CHECK(desc_len == ASI_PTP_DESCRIPTOR_SIZE);
    /* Verify patched physical_max in first contact X (offset 68) */
    CHECK(asi_get_le32(ptp_desc + 68u) == (uint32_t)axes.x.physical_max);

    /* Also test SPI 0xD9 dimension parser */
    uint8_t d9[17];
    d9[0] = 0xD9u;
    asi_put_le32(d9 + 1u, 12000u);
    asi_put_le32(d9 + 5u, 8000u);
    asi_put_le16(d9 + 9u, (uint16_t)(int16_t)-5000);
    asi_put_le16(d9 + 11u, (uint16_t)(int16_t)-3000);
    asi_put_le16(d9 + 13u, (uint16_t)5000);
    asi_put_le16(d9 + 15u, (uint16_t)3000);
    asi_trackpad_dims_t d9_dims;
    CHECK(asi_trackpad_dims_parse_d9(d9, sizeof(d9), &d9_dims) == ASI_OK);
    CHECK(d9_dims.width_hundredths_mm == 12000u && d9_dims.min_x == -5000);

    /* 2. PTP Feature Reports (Capabilities, THQA Cert, Input Mode, Selective) */
    asi_ptp_feature_state_t feat;
    asi_ptp_feature_init(&feat);
    uint8_t fbuf[300];
    size_t flen = 0u;

    CHECK(asi_ptp_get_feature(&feat, ASI_PTP_REPORT_CAPABILITIES, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(flen == ASI_PTP_CAPABILITIES_SIZE && fbuf[1] == ASI_PTP_MAX_CONTACTS);

    CHECK(asi_ptp_get_feature(&feat, ASI_PTP_REPORT_CERTIFICATION, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(flen == ASI_PTP_CERTIFICATION_SIZE && fbuf[0] == ASI_PTP_REPORT_CERTIFICATION && fbuf[1] == 0xFCu);

    /* Switch to PTP mode (3) */
    uint8_t set_ptp[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
    bool neutral_req = false;
    CHECK(asi_ptp_set_feature(&feat, ASI_PTP_REPORT_INPUT_MODE, set_ptp, 2u, false, &neutral_req) == ASI_OK);
    CHECK(!neutral_req);
    CHECK(feat.input_mode == ASI_PTP_INPUT_MODE_PTP);

    /* 3. Build a 6-finger DockChannel MTP packet (5 admitted + 1 suppressed,
     *    including extreme out-of-range coordinates for clamping & 1 palm) */
    uint8_t mtp_raw[ASI_APPLE_MT_MTP_HEADER_SIZE + 6u * ASI_APPLE_MT_CONTACT_STRIDE];
    memset(mtp_raw, 0, sizeof(mtp_raw));
    mtp_raw[0] = 0x02u; /* report ID */
    mtp_raw[1] = 0x01u; /* clickpad button pressed */
    mtp_raw[2] = 6u;    /* 6 wire contacts */

    /* Contact 0: below min_x / below min_y -> clamps to X=0, Y_apple=0 => Y_ptp=4095 */
    write_contact_record(mtp_raw + 16u + 0u * 30u, -12000, -9000, 600u);
    /* Contact 1: above max_x / above max_y -> clamps to X=4095, Y_apple=4095 => Y_ptp=0 */
    write_contact_record(mtp_raw + 16u + 1u * 30u,  12000, 12000, 650u);
    /* Contact 2: exact center (0, 4500) -> X=2048, Y_ptp=2047 */
    write_contact_record(mtp_raw + 16u + 2u * 30u,      0,  4500, 700u);
    /* Contact 3: valid normal finger */
    write_contact_record(mtp_raw + 16u + 3u * 30u,   3600,  2250, 550u);
    /* Contact 4: palm (touch_major >= 2200) -> confidence bit must be 0, tip bit 1 */
    write_contact_record(mtp_raw + 16u + 4u * 30u,  -3600,  6750, 2600u);
    /* Contact 5: 6th finger -> suppressed (Windows PTP max is 5 contacts) */
    write_contact_record(mtp_raw + 16u + 5u * 30u,   1000,  4000, 500u);

    asi_mt_frame_t mt;
    CHECK(asi_mt_decode_mtp_frame(mtp_raw, sizeof(mtp_raw), &mt) == ASI_OK);
    CHECK(mt.button == true);
    CHECK(mt.count == 6u);
    CHECK(mt.contacts[4].confident == false);

    asi_mt_tracker_t tracker;
    asi_mt_tracker_reset(&tracker);
    asi_ptp_frame_t ptp_frame;
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp_frame) == ASI_OK);
    CHECK(ptp_frame.count == 5u);
    CHECK(ptp_frame.active_count == 5u);
    CHECK(ptp_frame.suppressed_count == 1u);

    uint8_t ptp_rep[ASI_PTP_INPUT_REPORT_SIZE];
    size_t ptp_len = 0u;
    CHECK(asi_ptp_encode_input(&axes, &ptp_frame, 0x1234u, &feat,
                               ptp_rep, sizeof(ptp_rep), &ptp_len) == ASI_OK);
    CHECK(ptp_len == ASI_PTP_INPUT_REPORT_SIZE);
    CHECK(ptp_rep[0] == ASI_PTP_REPORT_INPUT);

    /* Contact 0: confident=1, tip=1 (0x03), id=0, X=0, Y=4095 */
    CHECK(ptp_rep[1] == 0x03u);
    CHECK(ptp_rep[2] == 0u);
    CHECK(asi_get_le16(ptp_rep + 3u) == 0u);
    CHECK(asi_get_le16(ptp_rep + 5u) == 4095u);

    /* Contact 1: confident=1, tip=1 (0x03), id=1, X=4095, Y=0 */
    CHECK(ptp_rep[7] == 0x03u);
    CHECK(ptp_rep[8] == 1u);
    CHECK(asi_get_le16(ptp_rep + 9u) == 4095u);
    CHECK(asi_get_le16(ptp_rep + 11u) == 0u);

    /* Contact 2: center (0, 0) -> X=2048, Y=2047 */
    CHECK(ptp_rep[13] == 0x03u);
    CHECK(ptp_rep[14] == 2u);
    CHECK(asi_get_le16(ptp_rep + 15u) == 2048u);
    CHECK(asi_get_le16(ptp_rep + 17u) == 2047u);

    /* Contact 4 (palm): confident=0, tip=1 (0x02), id=4 */
    CHECK(ptp_rep[25] == 0x02u);
    CHECK(ptp_rep[26] == 4u);

    /* Scan time, contact count, clickpad button */
    CHECK(asi_get_le16(ptp_rep + 31u) == 0x1234u);
    CHECK(ptp_rep[33] == 5u);
    CHECK(ptp_rep[34] == 1u);

    /* 4. Deferred mode change while contacts active requires neutral report */
    uint8_t set_mouse[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_MOUSE };
    CHECK(asi_ptp_set_feature(&feat, ASI_PTP_REPORT_INPUT_MODE, set_mouse, 2u, true, &neutral_req) == ASI_OK);
    CHECK(neutral_req == true);
    CHECK(asi_ptp_feature_take_neutral(&feat) == true);
    CHECK(asi_ptp_encode_neutral(0x1250u, ptp_rep, sizeof(ptp_rep), &ptp_len) == ASI_OK);
    CHECK(ptp_len == ASI_PTP_INPUT_REPORT_SIZE && ptp_rep[33] == 0u && ptp_rep[34] == 0u);
    /* Once contacts lift, deferred switch commits */
    CHECK(asi_ptp_feature_contacts_update(&feat, false) == false);
    CHECK(feat.input_mode == ASI_PTP_INPUT_MODE_MOUSE);

    /* 5. Verify Apple SPI-HID 48-byte multitouch frame decoder too */
    uint8_t spi_mt[ASI_APPLE_MT_SPI_HEADER_SIZE + 2u * ASI_APPLE_MT_CONTACT_STRIDE];
    memset(spi_mt, 0, sizeof(spi_mt));
    spi_mt[1]  = 1u; /* button */
    spi_mt[30] = 2u; /* count */
    spi_mt[31] = 1u; /* button mirror */
    write_contact_record(spi_mt + 48u + 0u * 30u, 1000, 500, 600u);
    write_contact_record(spi_mt + 48u + 1u * 30u, -500, 200, 0u); /* lifted: major == 0 */

    asi_mt_frame_t spi_decoded;
    CHECK(asi_mt_decode_spi_frame(spi_mt, sizeof(spi_mt), &spi_decoded) == ASI_OK);
    CHECK(spi_decoded.button == true);
    CHECK(spi_decoded.count == 1u);
    CHECK(spi_decoded.contacts[0].x == 1000 && spi_decoded.contacts[0].y == 500);
}

/* ==========================================================================
 * Test 7: End-to-End T6041 DockChannel FIFO -> HID Keyboard & PTP Pipeline
 * ========================================================================== */

static void test_e2e_dockchannel_hid_ptp_pipeline(void)
{
    sim_t6041_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    asi_mmio_ops_t mmio = {
        .read32  = sim_mmio_read32,
        .write32 = sim_mmio_write32,
        .read64  = sim_mmio_read64,
        .write64 = sim_mmio_write64,
        .ctx     = &hw
    };
    asi_dockchannel_cfg_t cfg;
    asi_dockchannel_cfg_t6041_defaults(&cfg, &mmio);

    asi_dockchannel_mtp_t dc;
    asi_transport_t transport;
    CHECK(asi_dockchannel_mtp_transport_bind(&dc, &cfg, &transport) == ASI_OK);
    CHECK(asi_transport_init(&transport) == ASI_OK);

    /* Verify RTKit crashlog endpoint transitions cleanly to CRASHED */
    sim_asc_iop_send(&hw, ASI_RTKIT_EP_CRASHLOG, 0xDEADu);
    CHECK(asi_rtkit_mtp_step(&dc) == ASI_ERR_PROTO);
    CHECK(dc.rtkit.state == ASI_RTKIT_STATE_CRASHED);

    /* Re-init with pre-booted RTKit for end-to-end HID/PTP pipeline */
    cfg.asc_base = 0u;
    CHECK(asi_dockchannel_mtp_transport_bind(&dc, &cfg, &transport) == ASI_OK);
    CHECK(asi_transport_init(&transport) == ASI_OK);

    asi_kbd_state_t kbd;
    asi_kbd_state_init(&kbd);
    asi_trackpad_dims_t dims;
    asi_trackpad_axes_t axes;
    asi_trackpad_dims_mac16_5_defaults(&dims);
    CHECK(asi_trackpad_axes_from_dims(&dims, &axes) == ASI_OK);
    asi_mt_tracker_t tracker;
    asi_mt_tracker_reset(&tracker);
    asi_ptp_feature_state_t feat;
    asi_ptp_feature_init(&feat);
    bool nreq = false;
    uint8_t set_ptp[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
    CHECK(asi_ptp_set_feature(&feat, ASI_PTP_REPORT_INPUT_MODE, set_ptp, 2u, false, &nreq) == ASI_OK);

    /* Inject keyboard Enter keypress + 2-finger trackpad touch + 1-finger lift */
    uint8_t kbd_in[8] = { ASI_HID_MOD_LGUI, 0u, ASI_HID_KEY_ENTER, 0, 0, 0, 0, 0 };
    uint8_t tp_f1[ASI_APPLE_MT_MTP_HEADER_SIZE + 2u * ASI_APPLE_MT_CONTACT_STRIDE];
    uint8_t tp_f2[ASI_APPLE_MT_MTP_HEADER_SIZE + 1u * ASI_APPLE_MT_CONTACT_STRIDE];
    memset(tp_f1, 0, sizeof(tp_f1));
    memset(tp_f2, 0, sizeof(tp_f2));
    tp_f1[0] = 0x02u; tp_f1[1] = 0u; tp_f1[2] = 2u;
    write_contact_record(tp_f1 + 16u + 0u * 30u, -2000,  1000, 600u);
    write_contact_record(tp_f1 + 16u + 1u * 30u,  2000, -1000, 600u);

    /* Frame 2: finger 0 lifts, finger 1 moves slightly -> must keep Windows ID 1 */
    tp_f2[0] = 0x02u; tp_f2[1] = 0u; tp_f2[2] = 1u;
    write_contact_record(tp_f2 + 16u + 0u * 30u,  2050,  -980, 600u);

    uint8_t wire[256];
    size_t wlen = 0u;
    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_KEYBOARD, ASI_MSG_INPUT_REPORT, 1u,
                                  ASI_DCHID_FLAG_BOOT_PROTO, 10u,
                                  kbd_in, sizeof(kbd_in), wire, sizeof(wire), &wlen) == ASI_OK);
    sim_dc_push_rx_bytes(&hw, wire, wlen);
    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_TRACKPAD, ASI_MSG_INPUT_REPORT, 2u,
                                  ASI_DCHID_FLAG_MULTITOUCH, 11u,
                                  tp_f1, sizeof(tp_f1), wire, sizeof(wire), &wlen) == ASI_OK);
    sim_dc_push_rx_bytes(&hw, wire, wlen);
    CHECK(asi_dchid_packet_encode(ASI_DCHID_SUBDEV_TRACKPAD, ASI_MSG_INPUT_REPORT, 2u,
                                  ASI_DCHID_FLAG_MULTITOUCH, 12u,
                                  tp_f2, sizeof(tp_f2), wire, sizeof(wire), &wlen) == ASI_OK);
    sim_dc_push_rx_bytes(&hw, wire, wlen);

    /* Event 1: Keyboard -> HID report */
    asi_rx_event_t ev;
    uint8_t hid_kbd[ASI_KBD_HID_REPORT_SIZE];
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(ev.subdev == ASI_SUBDEV_KEYBOARD);
    CHECK(asi_hid_kbd_translate(&kbd, ev.payload, ev.length, hid_kbd) == ASI_OK);
    CHECK(hid_kbd[1] == ASI_HID_MOD_LGUI && hid_kbd[3] == ASI_HID_KEY_ENTER);

    /* Event 2: 2 fingers down -> IDs 0 and 1 both tip=1 */
    asi_mt_frame_t mt;
    asi_ptp_frame_t ptp;
    uint8_t ptp_rep[ASI_PTP_INPUT_REPORT_SIZE];
    size_t plen = 0u;
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(ev.subdev == ASI_SUBDEV_TRACKPAD);
    CHECK(asi_mt_decode_mtp_frame(ev.payload, ev.length, &mt) == ASI_OK);
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(asi_ptp_encode_input(&axes, &ptp, 100u, &feat, ptp_rep, sizeof(ptp_rep), &plen) == ASI_OK);
    CHECK(ptp_rep[33] == 2u && ptp_rep[1] == 0x03u && ptp_rep[7] == 0x03u);

    /* Event 3: Finger 0 lifted -> ID 0 emits tip=0 (0x01), ID 1 stays tip=1 (0x03) */
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_COMPLETE);
    CHECK(asi_mt_decode_mtp_frame(ev.payload, ev.length, &mt) == ASI_OK);
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(asi_ptp_encode_input(&axes, &ptp, 200u, &feat, ptp_rep, sizeof(ptp_rep), &plen) == ASI_OK);
    CHECK(ptp_rep[33] == 2u);
    CHECK(ptp_rep[1] == 0x01u && ptp_rep[2] == 0u); /* ID 0 tip-up release */
    CHECK(ptp_rep[7] == 0x03u && ptp_rep[8] == 1u); /* ID 1 remains active */

    /* Reset drains cleanly */
    CHECK(asi_transport_reset(&transport) == ASI_OK);
}

/* ==========================================================================
 * Helpers for Real Apple MTP_REPORT_ID=0x75 Test Frames
 * ========================================================================== */

static void mtp75_init_frame(uint8_t *buf, size_t cap,
                             uint8_t num_fingers, bool click)
{
    memset(buf, 0, cap);
    buf[0]  = ASI_MTP75_REPORT_ID;
    buf[22] = num_fingers;
    buf[23] = click ? 0x01u : 0x00u;
}

static void mtp75_set_finger(uint8_t *buf, uint8_t idx,
                             uint8_t hover, uint8_t ctype,
                             int16_t x, int16_t y, int16_t touch_major)
{
    uint8_t *f = buf + ASI_MTP75_HEADER_SIZE + (size_t)idx * ASI_MTP75_FINGER_STRIDE;
    memset(f, 0, ASI_MTP75_FINGER_STRIDE);
    f[0] = (uint8_t)(idx + 1u);
    f[1] = hover;
    f[2] = ctype;
    asi_put_le16(f + 4u, (uint16_t)x);
    asi_put_le16(f + 6u, (uint16_t)y);
    asi_put_le16(f + 18u, (uint16_t)touch_major);
}

/* ==========================================================================
 * Test 8: Combined 3-TLC HID Descriptor Structural & Bit-Offset Validation
 * ========================================================================== */

static void test_mtp_combo_hid_descriptor_validation(void)
{
    size_t desc_len = 0u;
    const uint8_t *d = asi_hid_mtp_combo_get_descriptor(&desc_len);
    CHECK(d != NULL && desc_len > 100u);

    /* Minimal HID short-item parser to verify bit widths, nesting & usage offsets */
    int depth = 0;
    uint32_t usage_page = 0u;
    uint32_t report_size = 0u;
    uint32_t report_count = 0u;
    uint8_t report_id = 0u;

    uint32_t usages[16];
    size_t usage_cnt = 0u;

    uint32_t in_bits_01 = 0u, out_bits_01 = 0u;
    uint32_t in_bits_52 = 0u;
    uint32_t in_bits_02 = 0u;

    uint32_t consumer_bit_usage[16];
    memset(consumer_bit_usage, 0, sizeof(consumer_bit_usage));

    bool found_wheel = false;
    uint32_t wheel_bit_off = 0u;
    bool found_ac_pan = false;
    uint32_t ac_pan_bit_off = 0u;

    size_t pos = 0u;
    while (pos < desc_len) {
        uint8_t prefix = d[pos++];
        CHECK(prefix != 0xFEu); /* No long items expected */
        uint8_t sz_code = prefix & 0x03u;
        uint8_t sz = (sz_code == 3u) ? 4u : sz_code;
        uint8_t type = (prefix >> 2) & 0x03u;
        uint8_t tag  = (prefix >> 4) & 0x0Fu;
        CHECK(pos + sz <= desc_len);

        uint32_t val = 0u;
        for (uint8_t b = 0u; b < sz; ++b) {
            val |= ((uint32_t)d[pos + b]) << (8u * b);
        }
        pos += sz;

        if (type == 1u) { /* Global */
            if (tag == 0u) {
                usage_page = val;
            } else if (tag == 7u) {
                report_size = val;
            } else if (tag == 8u) {
                report_id = (uint8_t)val;
            } else if (tag == 9u) {
                report_count = val;
            }
        } else if (type == 2u) { /* Local */
            if (tag == 0u && usage_cnt < 16u) {
                usages[usage_cnt++] = val;
            }
        } else if (type == 0u) { /* Main */
            if (tag == 10u) { /* Collection */
                depth++;
            } else if (tag == 12u) { /* End Collection */
                depth--;
                CHECK(depth >= 0);
            } else if (tag == 8u) { /* Input */
                uint32_t bits = report_size * report_count;
                if (report_id == 0x01u) {
                    in_bits_01 += bits;
                } else if (report_id == 0x52u) {
                    if ((val & 0x01u) == 0u && report_size == 1u) {
                        for (uint32_t k = 0u; k < report_count; ++k) {
                            uint32_t u = (k < usage_cnt) ? usages[k] : 0u;
                            if (in_bits_52 + k < 16u) {
                                consumer_bit_usage[in_bits_52 + k] = u;
                            }
                        }
                    }
                    in_bits_52 += bits;
                } else if (report_id == 0x02u) {
                    if ((val & 0x01u) == 0u && report_size == 8u) {
                        for (uint32_t k = 0u; k < report_count; ++k) {
                            uint32_t u = (k < usage_cnt) ? usages[k] : 0u;
                            if (usage_page == 0x01u && u == 0x38u) {
                                found_wheel = true;
                                wheel_bit_off = in_bits_02 + k * 8u;
                            } else if (usage_page == 0x0Cu && u == 0x0238u) {
                                found_ac_pan = true;
                                ac_pan_bit_off = in_bits_02 + k * 8u;
                            }
                        }
                    }
                    in_bits_02 += bits;
                }
            } else if (tag == 9u) { /* Output */
                if (report_id == 0x01u) {
                    out_bits_01 += report_size * report_count;
                }
            }
            usage_cnt = 0u;
        }
    }

    CHECK(depth == 0);
    /* TLC 1 (0x01): 64 bits input (9B total), 8 bits LED output (2B total) */
    CHECK(in_bits_01 == 64u);
    CHECK(out_bits_01 == 8u);

    /* TLC 2 (0x52): 16 bits input (3B total), exact M2 Air bits 0..4 + Vol/Mute/Bright */
    CHECK(in_bits_52 == 16u);
    CHECK(consumer_bit_usage[0] == 0xCDu); /* Play/Pause */
    CHECK(consumer_bit_usage[1] == 0xB3u); /* Fast Forward */
    CHECK(consumer_bit_usage[2] == 0xB4u); /* Rewind */
    CHECK(consumer_bit_usage[3] == 0xB5u); /* Next Track */
    CHECK(consumer_bit_usage[4] == 0xB6u); /* Previous Track */
    CHECK(consumer_bit_usage[5] == 0xE2u); /* Mute */
    CHECK(consumer_bit_usage[6] == 0xE9u); /* Volume Up */
    CHECK(consumer_bit_usage[7] == 0xEAu); /* Volume Down */
    CHECK(consumer_bit_usage[8] == 0x6Fu); /* Brightness Up */
    CHECK(consumer_bit_usage[9] == 0x70u); /* Brightness Down */

    /* TLC 3 (0x02): 56 bits input (8B total: [0x02, btn, dx, dy, wheel_v, wheel_h, 0, 0]) */
    CHECK(in_bits_02 == 56u);
    CHECK(found_wheel && wheel_bit_off == 24u);   /* Byte 4 (after btn, x, y) */
    CHECK(found_ac_pan && ac_pan_bit_off == 32u); /* Byte 5 (after wheel_v) */
}

/* ==========================================================================
 * Test 9: Extended Keyboard Fn (Insert, F-Keys -> Consumer 0x52) & Padded LEDs
 * ========================================================================== */

static void test_keyboard_fn_consumer_and_leds(void)
{
    asi_kbd_state_t kbd;
    asi_kbd_state_init(&kbd);
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];

    /* Plain F5 without Fn stays F5 and does not trigger consumer report */
    uint8_t raw_f5[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, raw_f5, sizeof(raw_f5), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_F5);
    CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));

    /* Fn (bit 1 = 0x02) + Enter -> Insert */
    uint8_t raw_ins[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_ENTER, 0, 0, 0, 0, 0, 0x02u };
    CHECK(asi_hid_kbd_translate(&kbd, raw_ins, sizeof(raw_ins), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_INSERT);

    /* Fn + F10 (Mute) + F12 (Vol Up) + F2 (Brightness Up) -> 0x52 Consumer, keys suppressed */
    uint8_t raw_media[10] = {
        0x01u, 0u, 0u,
        ASI_HID_KEY_F10, ASI_HID_KEY_F12, ASI_HID_KEY_F2, 0, 0, 0,
        0x01u
    };
    CHECK(asi_hid_kbd_translate(&kbd, raw_media, sizeof(raw_media), krep) == ASI_OK);
    CHECK(krep[3] == 0u && krep[4] == 0u && krep[5] == 0u);
    CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
    CHECK(crep[0] == ASI_CONSUMER_REPORT_ID);
    CHECK(crep[1] == (ASI_CONSUMER_B1_MUTE | ASI_CONSUMER_B1_VOL_UP));
    CHECK(crep[2] == ASI_CONSUMER_B2_BRIGHT_UP);

    /* Fn + F1 (Brightness Down) + F7 (Prev) + F8 (Play/Pause) + F9 (Next) + F11 (Vol Down) */
    uint8_t raw_media2[10] = {
        0x01u, 0u, 0u,
        ASI_HID_KEY_F1, ASI_HID_KEY_F7, ASI_HID_KEY_F8,
        ASI_HID_KEY_F9, ASI_HID_KEY_F11, 0u,
        0x01u
    };
    CHECK(asi_hid_kbd_translate(&kbd, raw_media2, sizeof(raw_media2), krep) == ASI_OK);
    CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
    CHECK(crep[1] == (ASI_CONSUMER_B1_PREV_TRACK | ASI_CONSUMER_B1_PLAY_PAUSE |
                      ASI_CONSUMER_B1_NEXT_TRACK | ASI_CONSUMER_B1_VOL_DOWN));
    CHECK(crep[2] == ASI_CONSUMER_B2_BRIGHT_DOWN);

    /* Release Fn+F-keys -> Consumer clears cleanly to 0 */
    uint8_t raw_rel[10] = { 0x01u, 0u, 0u, 0, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, raw_rel, sizeof(raw_rel), krep) == ASI_OK);
    CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
    CHECK(crep[1] == 0u && crep[2] == 0u);

    /* Hardware 0x52 report preserves bits 0..4 and masks stray high bits */
    uint8_t hw52[2] = { 0x52u, 0xE1u }; /* bit 0 (Play/Pause) + stray 0xE0 */
    CHECK(asi_hid_kbd_update_hw_consumer(&kbd, hw52, sizeof(hw52), crep));
    CHECK(crep[0] == 0x52u && crep[1] == ASI_CONSUMER_B1_PLAY_PAUSE && crep[2] == 0u);

    /* Padded Windows LED output report (e.g. 9 bytes with Report ID 0x01) */
    uint8_t padded_leds[9] = {
        0x01u,
        ASI_HID_LED_CAPS_LOCK | ASI_HID_LED_SCROLL_LOCK | ASI_HID_LED_NUM_LOCK,
        0, 0, 0, 0, 0, 0, 0
    };
    uint8_t leds = 0u;
    CHECK(asi_hid_kbd_parse_leds(&kbd, padded_leds, sizeof(padded_leds), &leds) == ASI_OK);
    CHECK(leds == (ASI_HID_LED_CAPS_LOCK | ASI_HID_LED_SCROLL_LOCK | ASI_HID_LED_NUM_LOCK));
    CHECK(kbd.led_state == leds);
}

/* ==========================================================================
 * Test 10: MTP 0x75 Sub-Pixel Accumulator & Smooth Pointer Ballistics
 * ========================================================================== */

static void test_mtp75_ballistics_and_subpixel(void)
{
    asi_mtp75_state_t tp;
    asi_mtp75_init(&tp);
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + 2u * ASI_MTP75_FINGER_STRIDE];
    asi_mtp75_output_t out;

    /* Anchor 1 finger at (0, 0) */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 100u, &out) == ASI_OK);
    CHECK(out.count == 0u);

    /* Slow micro-movements: +4 raw units/frame (would be 0 forever with /8 truncation!).
     * With sub-pixel accumulation (gain=24/256): 4*24=96 per step -> emits +1 every ~2.67 steps. */
    int32_t total_dx = 0;
    int32_t total_dy = 0;
    int16_t cur_x = 0;
    int16_t cur_y = 0;
    for (int step = 1; step <= 12; ++step) {
        cur_x = (int16_t)(cur_x + 4);
        cur_y = (int16_t)(cur_y + 4); /* Apple Y up -> Windows Y down (negative dy) */
        mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
        mtp75_set_finger(pkt, 0u, 4u, 0u, cur_x, cur_y, 600);
        CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 100u + (uint64_t)step * 8u, &out) == ASI_OK);
        for (uint8_t r = 0u; r < out.count; ++r) {
            total_dx += (int8_t)out.reports[r][2];
            total_dy += (int8_t)out.reports[r][3];
            CHECK(out.reports[r][4] == 0u && out.reports[r][5] == 0u);
        }
    }
    /* 12 * 4 = 48 raw units * 24 / 256 = 4.5 -> exactly +4 dx, -4 dy (zero dead-zone!) */
    CHECK(total_dx == 4);
    CHECK(total_dy == -4);

    /* Verify exact sign symmetry moving back by -4 raw units/frame */
    int32_t back_dx = 0;
    tp.rem_x = 0;
    tp.rem_y = 0;
    for (int step = 1; step <= 12; ++step) {
        cur_x = (int16_t)(cur_x - 4);
        mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
        mtp75_set_finger(pkt, 0u, 4u, 0u, cur_x, cur_y, 600);
        CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 300u + (uint64_t)step * 8u, &out) == ASI_OK);
        for (uint8_t r = 0u; r < out.count; ++r) {
            back_dx += (int8_t)out.reports[r][2];
        }
    }
    CHECK(back_dx == -4);

    /* Fast swipe: +180 raw units in 1 frame -> accelerated gain (~84/256 -> ~59 px) */
    cur_x = (int16_t)(cur_x + 180);
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, cur_x, cur_y, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 500u, &out) == ASI_OK);
    CHECK(out.count == 1u);
    CHECK((int8_t)out.reports[0][2] >= 50);

    /* Absurd raw jump (> 3000) is ignored safely without cursor teleport */
    cur_x = (int16_t)(cur_x + 4000);
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, cur_x, cur_y, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 508u, &out) == ASI_OK);
    CHECK(out.count == 0u);
}

/* ==========================================================================
 * Test 11: MTP 0x75 2-Finger Smooth V/H Scroll & Anti-Jump Finger Transitions
 * ========================================================================== */

static void test_mtp75_two_finger_scroll(void)
{
    asi_mtp75_state_t tp;
    asi_mtp75_init(&tp);
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + 2u * ASI_MTP75_FINGER_STRIDE];
    asi_mtp75_output_t out;

    /* Anchor 2 fingers at (-500, 0) and (+500, 0) -> centroid (0, 0) */
    mtp75_init_frame(pkt, sizeof(pkt), 2u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -500, 0, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,  500, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 100u, &out) == ASI_OK);
    CHECK(out.count == 0u);

    /* Scroll 2 fingers UP by +30 raw units/frame x 8 frames = +240 units -> -2 natural wheel ticks */
    int32_t total_v = 0;
    int32_t total_h = 0;
    for (int step = 1; step <= 8; ++step) {
        int16_t y = (int16_t)(step * 30);
        mtp75_init_frame(pkt, sizeof(pkt), 2u, false);
        mtp75_set_finger(pkt, 0u, 4u, 0u, -500, y, 600);
        mtp75_set_finger(pkt, 1u, 4u, 0u,  500, y, 600);
        CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 100u + (uint64_t)step * 8u, &out) == ASI_OK);
        for (uint8_t r = 0u; r < out.count; ++r) {
            CHECK(out.reports[r][2] == 0u); /* Cursor X must stay 0 during 2F scroll */
            CHECK(out.reports[r][3] == 0u); /* Cursor Y must stay 0 during 2F scroll */
            total_v += (int8_t)out.reports[r][4];
            total_h += (int8_t)out.reports[r][5];
        }
    }
    CHECK(total_v == -2);
    CHECK(total_h == 0);

    /* Scroll 2 fingers RIGHT by +40 raw units/frame x 8 frames = +320 units -> -2 natural AC Pan */
    for (int step = 1; step <= 8; ++step) {
        int16_t dx = (int16_t)(step * 40);
        mtp75_init_frame(pkt, sizeof(pkt), 2u, false);
        mtp75_set_finger(pkt, 0u, 4u, 0u, (int16_t)(-500 + dx), 240, 600);
        mtp75_set_finger(pkt, 1u, 4u, 0u, (int16_t)( 500 + dx), 240, 600);
        CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 200u + (uint64_t)step * 8u, &out) == ASI_OK);
        for (uint8_t r = 0u; r < out.count; ++r) {
            CHECK(out.reports[r][2] == 0u && out.reports[r][3] == 0u);
            total_h += (int8_t)out.reports[r][5];
        }
    }
    CHECK(total_h == -2);

    /* Lift finger 0 (2F -> 1F transition): finger 1 is 500 units away from old centroid,
     * MUST re-anchor with ZERO cursor jump! */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 820, 240, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 300u, &out) == ASI_OK);
    CHECK(out.count == 0u);

    /* Verify non-natural scroll polarity flips cleanly */
    asi_mtp75_init(&tp);
    tp.natural_scroll = false;
    mtp75_init_frame(pkt, sizeof(pkt), 2u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -400, 0, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,  400, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 400u, &out) == ASI_OK);
    mtp75_init_frame(pkt, sizeof(pkt), 2u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -400, 120, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,  400, 120, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 408u, &out) == ASI_OK);
    CHECK(out.count == 1u && (int8_t)out.reports[0][4] == 1);
}

/* ==========================================================================
 * Test 12: MTP 0x75 Physical Multi-Finger Clicks (1F Left, 2F Right, 3F Middle)
 * ========================================================================== */

static void test_mtp75_multifinger_clicks(void)
{
    asi_mtp75_state_t tp;
    asi_mtp75_init(&tp);
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + 3u * ASI_MTP75_FINGER_STRIDE];
    asi_mtp75_output_t out;

    /* 1-finger physical click -> Left (0x01) */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 100u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);

    /* Adding a 2nd finger while Left click is held keeps Left latched (click-drag!) */
    mtp75_init_frame(pkt, sizeof(pkt), 2u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u, 500, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 116u, &out) == ASI_OK);
    CHECK(tp.prev_buttons == ASI_MTP75_BTN_LEFT);

    /* Release click + lift -> button clears to 0 and NO spurious tap fires */
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 130u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == 0u);
    CHECK(!tp.tap_release_pending);

    /* 2-finger physical click -> Right (0x02) */
    mtp75_init_frame(pkt, sizeof(pkt), 2u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -300, 0, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,  300, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 200u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_RIGHT);
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 220u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == 0u);

    /* 3-finger physical click -> Middle (0x04) */
    mtp75_init_frame(pkt, sizeof(pkt), 3u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -600, 0, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,    0, 0, 600);
    mtp75_set_finger(pkt, 2u, 4u, 0u,  600, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 300u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_MIDDLE);
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 320u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == 0u);

    /* Optional bottom-right corner click */
    tp.corner_right_click = true;
    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 3000, -2500, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 400u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_RIGHT);
}

/* ==========================================================================
 * Test 13: MTP 0x75 Tap-to-Click State Machine & Palm Rejection
 * ========================================================================== */

static void test_mtp75_tap_to_click_and_palm_rejection(void)
{
    asi_mtp75_state_t tp;
    asi_mtp75_init(&tp);
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + 3u * ASI_MTP75_FINGER_STRIDE];
    asi_mtp75_output_t out;
    uint8_t tick_rep[ASI_MTP75_MOUSE_REPORT_SIZE];

    /* 1. 1-finger quick tap (< 180 ms, < 120 units) -> Left press + timed release */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 100, 100, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 1000u, &out) == ASI_OK);
    CHECK(out.count == 0u);

    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 1070u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
    CHECK(tp.tap_release_pending);

    /* Before deadline: tick returns false */
    CHECK(!asi_mtp75_tick(&tp, 1085u, tick_rep));
    /* At/after deadline (1070 + 24 = 1094): tick emits clean release */
    CHECK(asi_mtp75_tick(&tp, 1094u, tick_rep));
    CHECK(tick_rep[0] == ASI_MTP75_MOUSE_REPORT_ID && tick_rep[1] == 0u);
    CHECK(!tp.tap_release_pending);

    /* 2. 2-finger quick tap with realistic stagger (0 -> 1 -> 2 -> 1 -> 0) -> Right click */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -300, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 2000u, &out) == ASI_OK);

    mtp75_init_frame(pkt, sizeof(pkt), 2u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -300, 0, 600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,  300, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 2015u, &out) == ASI_OK);

    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -300, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 2060u, &out) == ASI_OK);

    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 2080u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_RIGHT);
    CHECK(asi_mtp75_tick(&tp, 2110u, tick_rep));
    CHECK(tick_rep[1] == 0u);

    /* 3. Fast double-tap: 2nd finger lands BEFORE tap-1 release deadline -> flushes release first */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 3000u, &out) == ASI_OK);
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 3050u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);

    /* Tap 2 starts at 3060 (< 3074 deadline) -> immediately emits release for Tap 1! */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 5, 5, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 3060u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == 0u);

    /* Tap 2 lifts at 3110 -> emits Tap 2 press! */
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 3110u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
    CHECK(asi_mtp75_tick(&tp, 3140u, tick_rep) && tick_rep[1] == 0u);

    /* 4. Long touch (>= 180 ms) cancels tap */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 4000u, &out) == ASI_OK);
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 4200u, &out) == ASI_OK);
    CHECK(out.count == 0u);

    /* 5. Excessive movement (>= 120 raw units) cancels tap */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 5000u, &out) == ASI_OK);
    mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 150, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 5040u, &out) == ASI_OK);
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 5080u, &out) == ASI_OK);
    CHECK(out.count == 0u);

    /* 6. Palm rejection: large touch_major (>=2200), ctype==7, hover<3 or >5, major<=0 */
    mtp75_init_frame(pkt, sizeof(pkt), 3u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 2400);  /* Palm by touch_major */
    mtp75_set_finger(pkt, 1u, 4u, 7u, 100, 0, 600); /* Palm by contact_type == 7 */
    mtp75_set_finger(pkt, 2u, 2u, 0u, 200, 0, 600); /* Rejected hover < 3 */
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 6000u, &out) == ASI_OK);
    CHECK(!tp.have_prev && tp.prev_active_cnt == 0u);
    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 6050u, &out) == ASI_OK);
    CHECK(out.count == 0u); /* Rejected palm MUST NOT trigger tap-to-click */

    /* Simultaneous palm + 1 valid finger clicking -> stays Left Click (not 2F Right Click!) */
    mtp75_init_frame(pkt, sizeof(pkt), 2u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -2000, -1000, 2600); /* Resting palm */
    mtp75_set_finger(pkt, 1u, 4u, 0u,   500,   500,  600); /* Valid index finger */
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 7000u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
    CHECK(tp.prev_active_cnt == 1u);
}

/* ==========================================================================
 * Test 14: Keyboard Fn Release-Order Latching & 6KRO Rollover Safety
 * ========================================================================== */

static void test_keyboard_fn_release_order_and_rollover(void)
{
    asi_kbd_state_t kbd;
    asi_kbd_state_init(&kbd);
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];

    /* 1. Press Fn + Backspace -> emits Delete */
    uint8_t f1[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, 0, 0, 0, 0, 0, 0x01u };
    CHECK(asi_hid_kbd_translate(&kbd, f1, sizeof(f1), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_DELETE);

    /* Release Fn FIRST while still holding Backspace -> MUST stay Delete
     * (no spurious Backspace) and then release Delete cleanly when Backspace lifts! */
    uint8_t f2[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, f2, sizeof(f2), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_DELETE);

    uint8_t f3[10] = { 0x01u, 0u, 0u, 0, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, f3, sizeof(f3), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE);
    for (size_t i = 0u; i < ASI_KBD_MAX_KEYS; ++i) {
        CHECK(kbd.last_keys[i] == ASI_HID_KEY_NONE);
    }

    /* 2. Press Backspace WITHOUT Fn, then press Fn -> stays Backspace (no mid-hold flip) */
    uint8_t b1[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, 0, 0, 0, 0, 0, 0x00u };
    uint8_t b2[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, 0, 0, 0, 0, 0, 0x01u };
    CHECK(asi_hid_kbd_translate(&kbd, b1, sizeof(b1), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_BACKSPACE);
    CHECK(asi_hid_kbd_translate(&kbd, b2, sizeof(b2), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_BACKSPACE);
    CHECK(asi_hid_kbd_translate(&kbd, f3, sizeof(f3), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE);

    /* 3. Press Fn + F10 (Mute), release Fn FIRST -> NO spurious F10, Mute stays latched,
     *    then releasing F10 cleanly releases Mute! */
    uint8_t m1[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F10, 0, 0, 0, 0, 0, 0x01u };
    uint8_t m2[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F10, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, m1, sizeof(m1), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE);
    CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
    CHECK(crep[1] == ASI_CONSUMER_B1_MUTE);

    CHECK(asi_hid_kbd_translate(&kbd, m2, sizeof(m2), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE); /* No spurious F10! */
    CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep)); /* Mute still held */

    CHECK(asi_hid_kbd_translate(&kbd, f3, sizeof(f3), krep) == ASI_OK);
    CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
    CHECK(crep[1] == 0u && crep[2] == 0u); /* Mute cleanly released */

    /* 4. Slot-shift resilience: Fn+Backspace+Up -> release Backspace (Up shifts to slot 0)
     *    -> release Fn -> Up stays PageUp until released */
    uint8_t s1[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, ASI_HID_KEY_UP, 0, 0, 0, 0, 0x01u };
    uint8_t s2[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_UP, 0, 0, 0, 0, 0, 0x01u };
    uint8_t s3[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_UP, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, s1, sizeof(s1), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_DELETE && krep[4] == ASI_HID_KEY_PAGE_UP);
    CHECK(asi_hid_kbd_translate(&kbd, s2, sizeof(s2), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_PAGE_UP && krep[4] == ASI_HID_KEY_NONE);
    CHECK(asi_hid_kbd_translate(&kbd, s3, sizeof(s3), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_PAGE_UP);

    /* 5. Partial ErrorRollOver (0x01 in one slot) preserves last valid keys & updates mods */
    uint8_t ov[10] = { 0x01u, ASI_HID_MOD_LCTRL, 0u, 0, ASI_HID_KEY_ERR_ROLLOVER, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, ov, sizeof(ov), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_LCTRL && kbd.last_modifiers == ASI_HID_MOD_LCTRL);
    CHECK(krep[3] == ASI_HID_KEY_PAGE_UP);

    /* Release after rollover clears cleanly */
    CHECK(asi_hid_kbd_translate(&kbd, f3, sizeof(f3), krep) == ASI_OK);
    CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);

    /* 6. Negative / malformed inputs rejected cleanly */
    uint8_t short_buf[7] = { 0x01u };
    uint8_t bad_id[10]   = { 0x02u, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(asi_hid_kbd_translate(&kbd, short_buf, sizeof(short_buf), krep) == ASI_ERR_LENGTH);
    CHECK(asi_hid_kbd_translate(&kbd, bad_id, sizeof(bad_id), krep) == ASI_ERR_PROTO);
    CHECK(asi_hid_kbd_translate(NULL, f3, sizeof(f3), krep) == ASI_ERR_ARG);
}

/* ==========================================================================
 * Test 15: MTP 0x75 Fuzzing, UINT64_MAX Wraparound & Palm-Expansion Safety
 * ========================================================================== */

static void test_mtp75_fuzz_wraparound_and_palm_edge_cases(void)
{
    asi_mtp75_state_t tp;
    asi_mtp75_output_t out;
    uint8_t tick_rep[ASI_MTP75_MOUSE_REPORT_SIZE];
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + 20u * ASI_MTP75_FINGER_STRIDE];

    asi_mtp75_init(&tp);

    /* 1. Truncated, wrong-ID, and over-declared finger count packets */
    CHECK(asi_mtp75_process(&tp, pkt, 0u, 10u, &out) == ASI_ERR_LENGTH);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE - 1u, 10u, &out) == ASI_ERR_LENGTH);
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x74u;
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE, 10u, &out) == ASI_ERR_PROTO);

    /* num_fingers == 255 with header-only 38B payload -> clamped to 0 contacts safely */
    mtp75_init_frame(pkt, ASI_MTP75_HEADER_SIZE, 255u, false);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE, 20u, &out) == ASI_OK);
    CHECK(out.count == 0u && tp.prev_active_cnt == 0u);

    /* num_fingers == 255 with 20-finger payload -> capped safely at ASI_MTP75_MAX_CONTACTS (16) */
    mtp75_init_frame(pkt, sizeof(pkt), 255u, false);
    for (uint8_t i = 0u; i < 20u; ++i) {
        mtp75_set_finger(pkt, i, 4u, 0u, (int16_t)-32768, (int16_t)32767, 600);
    }
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 30u, &out) == ASI_OK);
    CHECK(tp.prev_active_cnt == ASI_MTP75_MAX_CONTACTS);

    /* 2. Tap timer wraparound across UINT64_MAX -> 0 */
    asi_mtp75_init(&tp);
    const uint64_t t_down = UINT64_MAX - 30ULL;
    mtp75_init_frame(pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE, 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 100, 100, 600);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE,
                            t_down, &out) == ASI_OK);

    /* Lift after 25ms (still before wraparound at UINT64_MAX - 5 -> deadline wraps to 18!) */
    mtp75_init_frame(pkt, ASI_MTP75_HEADER_SIZE, 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE, UINT64_MAX - 5ULL, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
    CHECK(tp.tap_release_pending);

    /* 4ms later (UINT64_MAX - 1): MUST NOT fire prematurely despite deadline wrapping to 18! */
    CHECK(!asi_mtp75_tick(&tp, UINT64_MAX - 1ULL, tick_rep));
    /* 15ms later (now_ms = 10): still before 24ms deadline */
    CHECK(!asi_mtp75_tick(&tp, 10ULL, tick_rep));
    /* 24ms later (now_ms = 18): releases cleanly! */
    CHECK(asi_mtp75_tick(&tp, 18ULL, tick_rep));
    CHECK(tick_rep[1] == 0u && !tp.tap_release_pending);

    /* 3. Backward clock glitch while tap release pending -> releases immediately (never sticks) */
    mtp75_init_frame(pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE, 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE,
                            1000ULL, &out) == ASI_OK);
    mtp75_init_frame(pkt, ASI_MTP75_HEADER_SIZE, 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE, 1050ULL, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
    CHECK(asi_mtp75_tick(&tp, 500ULL, tick_rep));
    CHECK(tick_rep[1] == 0u && !tp.tap_release_pending);

    /* 4. Palm expansion edge case: contact lands lightly then expands into palm (touch_major>=2200)
     *    -> active_cnt drops 1->0 in 16ms, MUST NOT trigger spurious tap-to-click! */
    asi_mtp75_init(&tp);
    mtp75_init_frame(pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE, 1u, false);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -1000, -500, 700);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE,
                            2000ULL, &out) == ASI_OK);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -1000, -500, 2500); /* Expands to palm */
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE,
                            2016ULL, &out) == ASI_OK);
    CHECK(out.count == 0u && !tp.tap_release_pending);

    /* Same when firmware reclassifies contact_type to 7 (palm) */
    mtp75_set_finger(pkt, 0u, 4u, 0u, -1000, -500, 700);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE,
                            3000ULL, &out) == ASI_OK);
    mtp75_set_finger(pkt, 0u, 4u, 7u, -1000, -500, 700);
    CHECK(asi_mtp75_process(&tp, pkt, ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE,
                            3016ULL, &out) == ASI_OK);
    CHECK(out.count == 0u && !tp.tap_release_pending);

    /* 5. Deterministic 2000-iteration fuzz sweep under ASan + UBSan */
    asi_mtp75_init(&tp);
    uint32_t rng = 0xA51F0221u;
    uint64_t now = 10000ULL;
    for (uint32_t iter = 0u; iter < 2000u; ++iter) {
        uint8_t fuzz_buf[600];
        rng = rng * 1664525u + 1013904223u;
        size_t flen = (size_t)(rng % sizeof(fuzz_buf));
        for (size_t b = 0u; b < flen; ++b) {
            rng = rng * 1664525u + 1013904223u;
            fuzz_buf[b] = (uint8_t)(rng >> 24);
        }
        if (flen > 0u && (iter & 3u) != 0u) {
            fuzz_buf[0] = ASI_MTP75_REPORT_ID;
        }
        now += (uint64_t)(rng & 31u);
        asi_status_t st = asi_mtp75_process(&tp, fuzz_buf, flen, now, &out);
        CHECK(st == ASI_OK || st == ASI_ERR_LENGTH || st == ASI_ERR_PROTO);
        CHECK(out.count <= ASI_MTP75_MAX_OUT_REPORTS);
        for (uint8_t r = 0u; r < out.count; ++r) {
            CHECK(out.reports[r][0] == ASI_MTP75_MOUSE_REPORT_ID);
            CHECK((out.reports[r][1] & 0xF8u) == 0u);
        }
        if (asi_mtp75_tick(&tp, now + 50ULL, tick_rep)) {
            CHECK(tick_rep[0] == ASI_MTP75_MOUSE_REPORT_ID);
        }
    }
}

/* ==========================================================================
 * Test 16: Stuck DockChannel FIFO Bounded Drain & SPI/Hungarian Negative Tests
 * ========================================================================== */

static uint32_t stuck_mmio_read32(void *ctx, uint64_t addr)
{
    uint32_t *reads = (uint32_t *)ctx;
    (void)addr;
    (*reads)++;
    /* Simulate wedged hardware returning all-1s (RX_COUNT=0xFFFFFFFF, RX8 valid=1, byte=0xFF) */
    return 0xFFFFFFFFu;
}

static void stuck_mmio_write32(void *ctx, uint64_t addr, uint32_t val)
{
    (void)ctx;
    (void)addr;
    (void)val;
}

static void test_dockchannel_stuck_fifo_bounded_and_spi_negative(void)
{
    /* 1. Wedged DockChannel FIFO returning 0xFFFFFFFF must NEVER livelock poll_rx or reset */
    uint32_t read_count = 0u;
    asi_mmio_ops_t stuck_mmio = {
        .read32  = stuck_mmio_read32,
        .write32 = stuck_mmio_write32,
        .read64  = NULL,
        .write64 = NULL,
        .ctx     = &read_count
    };
    asi_dockchannel_cfg_t cfg;
    asi_dockchannel_cfg_t6041_defaults(&cfg, &stuck_mmio);
    cfg.asc_base = 0u;

    asi_dockchannel_mtp_t dc;
    asi_transport_t transport;
    CHECK(asi_dockchannel_mtp_transport_bind(&dc, &cfg, &transport) == ASI_OK);
    CHECK(asi_transport_init(&transport) == ASI_OK);

    read_count = 0u;
    asi_rx_event_t ev;
    CHECK(asi_transport_poll_rx(&transport, &ev) == ASI_ERR_PROTO);
    CHECK(read_count > 0u && read_count < 20000u);

    read_count = 0u;
    CHECK(asi_transport_reset(&transport) == ASI_OK);
    CHECK(read_count > 0u && read_count < 20000u);

    /* 2. NULL / empty CRC edge cases */
    CHECK(asi_crc32_ieee(0x12345678u, NULL, 0u) == 0x12345678u);
    CHECK(asi_crc32_ieee(0x12345678u, NULL, 10u) == 0x12345678u);
    CHECK(asi_crc16_ccitt(0xFFFFu, NULL, 10u) == 0xFFFFu);
    CHECK(asi_crc16_usb(0x0000u, NULL, 10u) == 0x0000u);

    /* 3. SPI reassembler rejects zero-length non-final fragment */
    asi_spi_reassembler_t reasm;
    asi_spi_reassembler_reset(&reasm);
    asi_spi_packet_view_t bad_frag = {
        .flags     = ASI_SPI_PKT_READ,
        .device    = ASI_SPI_DEV_TRACKPAD,
        .offset    = 0u,
        .remaining = 32u,
        .length    = 0u,
        .data      = NULL
    };
    asi_spi_message_view_t msg_view;
    CHECK(asi_spi_reassembler_push(&reasm, &bad_frag, &msg_view) == ASI_ERR_PROTO);
    CHECK(!reasm.active);

    /* 4. SPI multitouch decoder: 46B 0-contact compact frame OK, 76B truncated 1-contact rejected */
    uint8_t spi_compact[46];
    memset(spi_compact, 0, sizeof(spi_compact));
    asi_mt_frame_t mt;
    CHECK(asi_mt_decode_spi_frame(spi_compact, sizeof(spi_compact), &mt) == ASI_OK);
    CHECK(mt.count == 0u);

    uint8_t spi_trunc[46u + ASI_APPLE_MT_CONTACT_STRIDE];
    memset(spi_trunc, 0, sizeof(spi_trunc));
    spi_trunc[ASI_APPLE_MT_SPI_COUNT_OFF] = 1u;
    CHECK(asi_mt_decode_spi_frame(spi_trunc, sizeof(spi_trunc), &mt) == ASI_ERR_LENGTH);

    /* 5. Hungarian tracker with extreme INT32_MIN / INT32_MAX saturated-distance contacts */
    asi_mt_tracker_t tracker;
    asi_mt_tracker_reset(&tracker);
    asi_mt_frame_t f_ext1, f_ext2;
    asi_ptp_frame_t ptp;
    memset(&f_ext1, 0, sizeof(f_ext1));
    memset(&f_ext2, 0, sizeof(f_ext2));
    f_ext1.count = 2u;
    f_ext1.contacts[0] = (asi_mt_contact_t){ .x = (-2147483647 - 1), .y = (-2147483647 - 1), .touch_major = 500u, .confident = true };
    f_ext1.contacts[1] = (asi_mt_contact_t){ .x = 2147483647, .y = 2147483647, .touch_major = 500u, .confident = true };
    CHECK(asi_mt_tracker_update(&tracker, &f_ext1, &ptp) == ASI_OK);
    CHECK(ptp.count == 2u);

    f_ext2.count = 2u;
    f_ext2.contacts[0] = (asi_mt_contact_t){ .x = 2147483647, .y = (-2147483647 - 1), .touch_major = 500u, .confident = true };
    f_ext2.contacts[1] = (asi_mt_contact_t){ .x = (-2147483647 - 1), .y = 2147483647, .touch_major = 500u, .confident = true };
    /* Saturated 4-billion-unit jump exceeds single-frame association gate:
     * emits 2 clean TipSwitch=0 lifts + 2 new TipSwitch=1 touches (active_count==2, count==4)
     * with zero signed overflow or UBSan faults. */
    CHECK(asi_mt_tracker_update(&tracker, &f_ext2, &ptp) == ASI_OK);
    CHECK(ptp.active_count == 2u && ptp.count == 4u);
}

/* ==========================================================================
 * Test 17: S0ix / D3 Teardown Clean-Release Contract (No Stuck Keys/Touches)
 * ========================================================================== */

static void test_sleep_teardown_release_contract(void)
{
    asi_kbd_state_t kbd;
    asi_mtp75_state_t tp;
    asi_mt_tracker_t tracker;
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];
    uint8_t ptp_neutral[ASI_PTP_INPUT_REPORT_SIZE];
    size_t neutral_len = 0u;
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
    asi_mtp75_output_t out;

    asi_kbd_state_init(&kbd);
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    asi_mtp75_init(&tp);
    asi_mt_tracker_reset(&tracker);

    /* Simulate keys + Fn + Consumer Mute + Trackpad Left Click held right before S0ix */
    uint8_t held[10] = { 0x01u, ASI_HID_MOD_LCTRL, 0u, ASI_HID_KEY_BACKSPACE, ASI_HID_KEY_F10, 0, 0, 0, 0, 0x01u };
    CHECK(asi_hid_kbd_translate(&kbd, held, sizeof(held), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_LCTRL && krep[3] == ASI_HID_KEY_DELETE);
    CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
    CHECK(crep[1] == ASI_CONSUMER_B1_MUTE);

    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 500ULL, &out) == ASI_OK);
    CHECK(tp.prev_buttons == ASI_MTP75_BTN_LEFT);

    /* D0Exit resets all states and produces clean neutral PTP report */
    CHECK(asi_ptp_encode_neutral(0x55AAu, ptp_neutral, sizeof(ptp_neutral), &neutral_len) == ASI_OK);
    CHECK(neutral_len == ASI_PTP_INPUT_REPORT_SIZE);
    CHECK(ptp_neutral[0] == ASI_PTP_REPORT_INPUT && ptp_neutral[33] == 0u && ptp_neutral[34] == 0u);

    asi_kbd_state_init(&kbd);
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    asi_mtp75_init(&tp);
    asi_mt_tracker_reset(&tracker);

    /* After wake: no residual Fn latch, no held modifiers/keys, no latched click */
    uint8_t wake_bs[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, wake_bs, sizeof(wake_bs), krep) == ASI_OK);
    CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_BACKSPACE);
    CHECK(tp.prev_buttons == 0u && !tp.tap_release_pending && !tp.have_prev);
}

/* ==========================================================================
 * Test 18: S0ix Sleep-Wake VHF Lifecycle Contract (Prepare/Release Hardware)
 *
 * Mirrors the KMDF + VHF lifecycle in win/apple_input_kmdf.c:
 *   - PrepareHardware: VhfCreate + VhfStart ONCE (persistent across S0ix)
 *   - D0Entry / D0EntryPostIrq: idempotent transport re-init, IoActive=true,
 *     re-arm PollTimer & IRQ mask
 *   - D0ExitPreIrq: IoActive=false, DcPollActive=false, mask/ack DC IRQ,
 *     emit neutral release reports over still-live VHF handles, stop PollTimer
 *   - D0Exit: quiesce transport ONLY (NO VhfDelete!)
 *   - WriteReport while !IoActive: updates LED state cleanly, touches 0 HW
 *   - ReleaseHardware: ONLY place where VhfDelete is invoked
 * ========================================================================== */

typedef struct {
    bool     alive;
    uint32_t create_count;
    uint32_t delete_count;
    uint32_t submit_count;
    uint8_t  last_report_id;
    uint8_t  last_report[ASI_PTP_INPUT_REPORT_SIZE];
    size_t   last_report_len;
    uint32_t kbd_release_count;
    uint32_t consumer_release_count;
    uint32_t mouse_release_count;
    uint32_t ptp_neutral_count;
} sim_vhf_handle_t;

typedef struct {
    asi_transport_kind_t    kind;
    asi_transport_t         transport;
    asi_spi_hid_t           spi_impl;
    asi_dockchannel_mtp_t   dc_impl;
    sim_t6041_hw_t         *dc_hw;
    sim_spi_bus_t          *spi_bus;

    sim_vhf_handle_t        kbd_vhf;
    sim_vhf_handle_t        tp_vhf;

    bool                    io_active;
    bool                    dc_poll_active;
    bool                    irq_enabled;
    bool                    poll_timer_active;
    bool                    transport_initialized;

    asi_kbd_state_t         kbd;
    asi_mtp75_state_t       mtp75;
    asi_trackpad_axes_t     tp_axes;
    asi_mt_tracker_t        mt_tracker;
    asi_ptp_feature_state_t ptp_features;
    bool                    contacts_active;
    uint8_t                 tp_prev_buttons;
    uint32_t                write_report_count;
} sim_kmdf_s0ix_dev_t;

static void sim_vhf_submit(sim_vhf_handle_t *h, uint8_t report_id,
                           const uint8_t *buf, size_t len)
{
    if (!h || !h->alive || !buf || len == 0u || len > sizeof(h->last_report)) {
        return;
    }
    h->submit_count++;
    h->last_report_id = report_id;
    h->last_report_len = len;
    memcpy(h->last_report, buf, len);

    if (report_id == ASI_KBD_REPORT_ID && len == ASI_KBD_HID_REPORT_SIZE) {
        bool all_zero = (buf[1] == 0u);
        for (size_t i = 3u; i < ASI_KBD_HID_REPORT_SIZE; ++i) {
            if (buf[i] != 0u) {
                all_zero = false;
            }
        }
        if (all_zero) {
            h->kbd_release_count++;
        }
    } else if (report_id == ASI_CONSUMER_REPORT_ID &&
               len == ASI_CONSUMER_HID_REPORT_SIZE &&
               buf[1] == 0u && buf[2] == 0u) {
        h->consumer_release_count++;
    } else if (report_id == ASI_MTP75_MOUSE_REPORT_ID &&
               len == ASI_MTP75_MOUSE_REPORT_SIZE &&
               buf[1] == 0u && buf[2] == 0u && buf[3] == 0u &&
               buf[4] == 0u && buf[5] == 0u) {
        h->mouse_release_count++;
    } else if (report_id == ASI_PTP_REPORT_INPUT &&
               len == ASI_PTP_INPUT_REPORT_SIZE &&
               buf[33] == 0u && buf[34] == 0u) {
        h->ptp_neutral_count++;
    }
}

static void sim_kmdf_reset_input_states(sim_kmdf_s0ix_dev_t *dev, bool emit_release)
{
    if (emit_release && dev->kbd_vhf.alive) {
        bool kbd_held = (dev->kbd.last_modifiers != 0u);
        for (size_t i = 0u; i < ASI_KBD_MAX_KEYS; ++i) {
            if (dev->kbd.last_keys[i] != 0u) {
                kbd_held = true;
                break;
            }
        }
        if (kbd_held) {
            uint8_t krel[ASI_KBD_HID_REPORT_SIZE];
            memset(krel, 0, sizeof(krel));
            krel[0] = ASI_KBD_REPORT_ID;
            sim_vhf_submit(&dev->kbd_vhf, ASI_KBD_REPORT_ID, krel, sizeof(krel));
        }
        if (dev->kbd.last_consumer_b1 != 0u || dev->kbd.last_consumer_b2 != 0u) {
            uint8_t crel[ASI_CONSUMER_HID_REPORT_SIZE] = { ASI_CONSUMER_REPORT_ID, 0u, 0u };
            sim_vhf_submit(&dev->kbd_vhf, ASI_CONSUMER_REPORT_ID, crel, sizeof(crel));
        }
        if (dev->tp_prev_buttons != 0u || dev->mtp75.prev_buttons != 0u) {
            uint8_t mrel[ASI_MTP75_MOUSE_REPORT_SIZE];
            memset(mrel, 0, sizeof(mrel));
            mrel[0] = ASI_MTP75_MOUSE_REPORT_ID;
            sim_vhf_submit(&dev->kbd_vhf, ASI_MTP75_MOUSE_REPORT_ID, mrel, sizeof(mrel));
        }
    }

    bool contacts_active = dev->contacts_active;
    dev->contacts_active = false;
    (void)asi_ptp_feature_contacts_update(&dev->ptp_features, false);

    if (emit_release && contacts_active && dev->tp_vhf.alive) {
        uint8_t ptp_rel[ASI_PTP_INPUT_REPORT_SIZE];
        size_t rel_len = 0u;
        if (asi_ptp_encode_neutral(0x1234u, ptp_rel, sizeof(ptp_rel), &rel_len) == ASI_OK &&
            rel_len > 0u) {
            sim_vhf_submit(&dev->tp_vhf, ASI_PTP_REPORT_INPUT, ptp_rel, rel_len);
        }
    }

    uint8_t saved_leds    = dev->kbd.led_state;
    bool    saved_fn_mode = dev->kbd.fn_media_default;
    bool    saved_globe   = dev->kbd.globe_layout_switch;
    asi_kbd_state_init(&dev->kbd);
    dev->kbd.led_state           = saved_leds;
    dev->kbd.fn_media_default    = saved_fn_mode;
    dev->kbd.globe_layout_switch = saved_globe;

    asi_mtp75_init(&dev->mtp75);
    dev->tp_prev_buttons = 0u;
    asi_mt_tracker_reset(&dev->mt_tracker);
}

static asi_status_t sim_kmdf_prepare_hardware(sim_kmdf_s0ix_dev_t *dev,
                                              asi_transport_kind_t kind,
                                              sim_t6041_hw_t *dc_hw,
                                              sim_spi_bus_t *spi_bus)
{
    asi_trackpad_dims_t dims;
    asi_status_t st;

    memset(dev, 0, sizeof(*dev));
    dev->kind    = kind;
    dev->dc_hw   = dc_hw;
    dev->spi_bus = spi_bus;

    if (kind == ASI_TRANSPORT_SPI_HID) {
        asi_spi_bus_ops_t ops = {
            .xfer         = sim_spi_xfer,
            .irq_asserted = sim_spi_irq_asserted,
            .irq_ack      = sim_spi_irq_ack,
            .cs_reset     = sim_spi_cs_reset,
            .ctx          = spi_bus
        };
        st = asi_spi_hid_transport_bind(&dev->spi_impl, &ops, ASI_SPI_CRC_USB,
                                        &dev->transport);
    } else {
        asi_mmio_ops_t mmio = {
            .read32  = sim_mmio_read32,
            .write32 = sim_mmio_write32,
            .read64  = sim_mmio_read64,
            .write64 = sim_mmio_write64,
            .ctx     = dc_hw
        };
        asi_dockchannel_cfg_t cfg;
        asi_dockchannel_cfg_t6041_defaults(&cfg, &mmio);
        cfg.asc_base = 0u;
        st = asi_dockchannel_mtp_transport_bind(&dev->dc_impl, &cfg,
                                                &dev->transport);
    }
    if (st != ASI_OK) {
        return st;
    }

    asi_kbd_state_init(&dev->kbd);
    asi_mtp75_init(&dev->mtp75);
    asi_trackpad_dims_mac16_5_defaults(&dims);
    (void)asi_trackpad_axes_from_dims(&dims, &dev->tp_axes);
    asi_mt_tracker_reset(&dev->mt_tracker);
    asi_ptp_feature_init(&dev->ptp_features);

    /* VHF Create + Start ONCE in PrepareHardware */
    dev->kbd_vhf.alive = true;
    dev->kbd_vhf.create_count++;
    if (kind == ASI_TRANSPORT_SPI_HID) {
        dev->tp_vhf.alive = true;
        dev->tp_vhf.create_count++;
    }
    return ASI_OK;
}

static asi_status_t sim_kmdf_d0_entry(sim_kmdf_s0ix_dev_t *dev)
{
    dev->io_active      = false;
    dev->dc_poll_active = false;
    dev->irq_enabled    = false;
    sim_kmdf_reset_input_states(dev, false);

    if (dev->kind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        uint8_t trash[256];
        dev->dc_hw->irq_mask = 0u;
        while (dev->dc_hw->rx_used > 0u) {
            (void)asi_dc_fifo_read(&dev->dc_impl, trash, sizeof(trash));
        }
        dev->dc_hw->irq_flag = 0u;
        dev->dc_hw->rx_thresh = 8u;
        dev->transport_initialized = true;
        dev->io_active             = true;
        dev->dc_poll_active        = true;
        dev->poll_timer_active     = true;
        return ASI_OK;
    }

    asi_status_t st = asi_transport_init(&dev->transport);
    if (st == ASI_OK) {
        dev->transport_initialized = true;
        dev->io_active             = true;
    }
    return st;
}

static void sim_kmdf_d0_entry_post_irq(sim_kmdf_s0ix_dev_t *dev)
{
    dev->irq_enabled = true;
    if (dev->kind == ASI_TRANSPORT_DOCKCHANNEL_MTP &&
        dev->io_active && dev->dc_poll_active) {
        dev->dc_hw->irq_mask = ASI_DC_IRQ_RX;
    }
}

static void sim_kmdf_d0_exit_pre_irq(sim_kmdf_s0ix_dev_t *dev)
{
    dev->io_active      = false;
    dev->dc_poll_active = false;
    dev->irq_enabled    = false;
    if (dev->kind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        dev->dc_hw->irq_mask = 0u;
        dev->dc_hw->irq_flag = 0u;
    }
    sim_kmdf_reset_input_states(dev, true);
    dev->poll_timer_active = false;
    /* KeyboardVhf & TrackpadVhf remain alive across S0ix! */
}

static void sim_kmdf_d0_exit(sim_kmdf_s0ix_dev_t *dev)
{
    dev->poll_timer_active = false;
    dev->io_active         = false;
    dev->dc_poll_active    = false;
    dev->irq_enabled       = false;
    sim_kmdf_reset_input_states(dev, true);

    if (dev->kind == ASI_TRANSPORT_DOCKCHANNEL_MTP) {
        uint8_t trash[256];
        dev->dc_hw->irq_mask = 0u;
        while (dev->dc_hw->rx_used > 0u) {
            (void)asi_dc_fifo_read(&dev->dc_impl, trash, sizeof(trash));
        }
        dev->dc_hw->irq_flag = 0u;
    } else {
        (void)asi_transport_reset(&dev->transport);
    }
    /* NEVER call VhfDelete in D0Exit! */
}

static void sim_kmdf_release_hardware(sim_kmdf_s0ix_dev_t *dev)
{
    dev->io_active             = false;
    dev->dc_poll_active        = false;
    dev->irq_enabled           = false;
    dev->transport_initialized = false;
    if (dev->kind == ASI_TRANSPORT_DOCKCHANNEL_MTP && dev->dc_hw) {
        dev->dc_hw->irq_mask = 0u;
        dev->dc_hw->irq_flag = 0u;
    }
    sim_kmdf_reset_input_states(dev, true);
    dev->poll_timer_active = false;

    /* VhfDelete invoked ONLY in ReleaseHardware */
    if (dev->tp_vhf.alive) {
        dev->tp_vhf.alive = false;
        dev->tp_vhf.delete_count++;
    }
    if (dev->kbd_vhf.alive) {
        dev->kbd_vhf.alive = false;
        dev->kbd_vhf.delete_count++;
    }
}

static bool sim_kmdf_kbd_write_report(sim_kmdf_s0ix_dev_t *dev,
                                      const uint8_t *buf, size_t len)
{
    uint8_t leds = 0u;
    dev->write_report_count++;
    if (buf && len > 0u) {
        asi_kbd_state_t tmp;
        asi_kbd_state_init(&tmp);
        if (asi_hid_kbd_parse_leds(&tmp, buf, len, &leds) == ASI_OK) {
            dev->kbd.led_state = leds;
        }
    }
    /* Safe at <= DISPATCH_LEVEL even while !io_active; never touches HW */
    return true;
}

static void test_s0ix_vhf_lifecycle_sleep_wake_contract(void)
{
    /* --- Part A: DockChannel MTP (ACPI\APPL0004) across 2 S0ix cycles --- */
    sim_t6041_hw_t dc_hw;
    memset(&dc_hw, 0, sizeof(dc_hw));
    const uint8_t stale_bytes[16] = { 0xDEu, 0xADu, 0xBEu, 0xEFu };
    sim_dc_push_rx_bytes(&dc_hw, stale_bytes, sizeof(stale_bytes));

    sim_kmdf_s0ix_dev_t dev;
    CHECK(sim_kmdf_prepare_hardware(&dev, ASI_TRANSPORT_DOCKCHANNEL_MTP,
                                    &dc_hw, NULL) == ASI_OK);
    asi_kbd_set_fn_mode(&dev.kbd, ASI_FN_MODE_STANDARD);
    CHECK(dev.kbd_vhf.alive && dev.kbd_vhf.create_count == 1u &&
          dev.kbd_vhf.delete_count == 0u);
    CHECK(!dev.io_active && !dev.dc_poll_active && !dev.irq_enabled);

    /* Cold boot D0Entry -> D0EntryPostIrq */
    CHECK(sim_kmdf_d0_entry(&dev) == ASI_OK);
    CHECK(dc_hw.rx_used == 0u && dc_hw.irq_mask == 0u && dc_hw.rx_thresh == 8u);
    CHECK(dev.io_active && dev.dc_poll_active && dev.poll_timer_active && !dev.irq_enabled);
    sim_kmdf_d0_entry_post_irq(&dev);
    CHECK(dev.irq_enabled && dc_hw.irq_mask == ASI_DC_IRQ_RX);
    CHECK(dev.kbd_vhf.create_count == 1u && dev.kbd_vhf.delete_count == 0u);

    for (uint32_t cycle = 0u; cycle < 2u; ++cycle) {
        uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
        uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];
        uint8_t pkt[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
        asi_mtp75_output_t out;

        /* Active keys + consumer Mute + trackpad click right before S0ix */
        uint8_t held[10] = { 0x01u, ASI_HID_MOD_LCTRL, 0u,
                             ASI_HID_KEY_BACKSPACE, ASI_HID_KEY_F10,
                             0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&dev.kbd, held, sizeof(held), krep) == ASI_OK);
        sim_vhf_submit(&dev.kbd_vhf, ASI_KBD_REPORT_ID, krep, sizeof(krep));
        CHECK(asi_hid_kbd_build_consumer_report(&dev.kbd, crep));
        sim_vhf_submit(&dev.kbd_vhf, ASI_CONSUMER_REPORT_ID, crep, sizeof(crep));

        mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
        mtp75_set_finger(pkt, 0u, 4u, 0u, 0, 0, 600);
        CHECK(asi_mtp75_process(&dev.mtp75, pkt, sizeof(pkt),
                                1000ULL + cycle * 500ULL, &out) == ASI_OK);
        CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
        dev.tp_prev_buttons = out.reports[0][1];
        sim_vhf_submit(&dev.kbd_vhf, ASI_MTP75_MOUSE_REPORT_ID,
                       out.reports[0], ASI_MTP75_MOUSE_REPORT_SIZE);

        /* Set CapsLock LED before sleep */
        uint8_t led_caps[2] = { ASI_KBD_REPORT_ID, ASI_HID_LED_CAPS_LOCK };
        CHECK(sim_kmdf_kbd_write_report(&dev, led_caps, sizeof(led_caps)));
        CHECK(dev.kbd.led_state == ASI_HID_LED_CAPS_LOCK);

        /* Enter S0ix: D0ExitPreIrq */
        uint32_t krel_before = dev.kbd_vhf.kbd_release_count;
        uint32_t crel_before = dev.kbd_vhf.consumer_release_count;
        uint32_t mrel_before = dev.kbd_vhf.mouse_release_count;
        sim_kmdf_d0_exit_pre_irq(&dev);

        CHECK(!dev.io_active && !dev.dc_poll_active && !dev.irq_enabled);
        CHECK(!dev.poll_timer_active);
        CHECK(dc_hw.irq_mask == 0u && dc_hw.irq_flag == 0u);
        /* Clean neutral release reports emitted over still-live VHFHANDLE */
        CHECK(dev.kbd_vhf.kbd_release_count == krel_before + 1u);
        CHECK(dev.kbd_vhf.consumer_release_count == crel_before + 1u);
        CHECK(dev.kbd_vhf.mouse_release_count == mrel_before + 1u);
        /* VHF stays ALIVE across S0ix (0 VhfDelete calls!) */
        CHECK(dev.kbd_vhf.alive && dev.kbd_vhf.delete_count == 0u);
        CHECK(dev.kbd.led_state == ASI_HID_LED_CAPS_LOCK);
        CHECK(!dev.kbd.fn_media_default && dev.kbd.globe_layout_switch);

        /* D0Exit quiesces transport without deleting VHF or duplicating releases */
        sim_dc_push_rx_bytes(&dc_hw, stale_bytes, 8u);
        sim_kmdf_d0_exit(&dev);
        CHECK(dc_hw.rx_used == 0u && dc_hw.irq_mask == 0u);
        CHECK(dev.kbd_vhf.alive && dev.kbd_vhf.delete_count == 0u);
        CHECK(dev.kbd_vhf.kbd_release_count == krel_before + 1u);
        CHECK(dev.kbd_vhf.consumer_release_count == crel_before + 1u);
        CHECK(dev.kbd_vhf.mouse_release_count == mrel_before + 1u);

        /* While in S0ix (!io_active): LED WriteReport still succeeds safely */
        uint8_t led_both[2] = { ASI_KBD_REPORT_ID,
                                (uint8_t)(ASI_HID_LED_NUM_LOCK | ASI_HID_LED_CAPS_LOCK) };
        CHECK(sim_kmdf_kbd_write_report(&dev, led_both, sizeof(led_both)));
        CHECK(dev.kbd.led_state == (ASI_HID_LED_NUM_LOCK | ASI_HID_LED_CAPS_LOCK));
        CHECK(dc_hw.irq_mask == 0u && !dev.poll_timer_active);

        /* Wake from S0ix: D0Entry -> D0EntryPostIrq */
        sim_dc_push_rx_bytes(&dc_hw, stale_bytes, 12u);
        CHECK(sim_kmdf_d0_entry(&dev) == ASI_OK);
        CHECK(dc_hw.rx_used == 0u && dev.io_active && dev.dc_poll_active &&
              dev.poll_timer_active && !dev.irq_enabled);
        sim_kmdf_d0_entry_post_irq(&dev);
        CHECK(dev.irq_enabled && dc_hw.irq_mask == ASI_DC_IRQ_RX);
        /* Zero VHF teardown or re-creation across S0ix cycles! */
        CHECK(dev.kbd_vhf.alive && dev.kbd_vhf.create_count == 1u &&
              dev.kbd_vhf.delete_count == 0u);
        CHECK(dev.kbd.led_state == (ASI_HID_LED_NUM_LOCK | ASI_HID_LED_CAPS_LOCK));

        /* Seamless keyboard + trackpad resume immediately after wake */
        uint8_t wake_key[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_BACKSPACE, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&dev.kbd, wake_key, sizeof(wake_key), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_BACKSPACE);

        mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
        mtp75_set_finger(pkt, 0u, 4u, 0u, 100, 100, 600);
        CHECK(asi_mtp75_process(&dev.mtp75, pkt, sizeof(pkt),
                                2000ULL + cycle * 500ULL, &out) == ASI_OK);
        mtp75_set_finger(pkt, 0u, 4u, 0u, 160, 100, 600);
        CHECK(asi_mtp75_process(&dev.mtp75, pkt, sizeof(pkt),
                                2008ULL + cycle * 500ULL, &out) == ASI_OK);
        CHECK(out.count == 1u && (int8_t)out.reports[0][2] > 0 && out.reports[0][1] == 0u);
    }

    /* ReleaseHardware: ONLY place where VhfDelete runs */
    sim_kmdf_release_hardware(&dev);
    CHECK(!dev.kbd_vhf.alive && dev.kbd_vhf.delete_count == 1u);
    CHECK(!dev.io_active && !dev.dc_poll_active && !dev.poll_timer_active);

    /* --- Part B: SPI-HID + Precision Touchpad (ACPI\APPL0001) S0ix lifecycle --- */
    sim_spi_bus_t spi_bus;
    memset(&spi_bus, 0, sizeof(spi_bus));
    CHECK(sim_kmdf_prepare_hardware(&dev, ASI_TRANSPORT_SPI_HID,
                                    NULL, &spi_bus) == ASI_OK);
    CHECK(dev.kbd_vhf.alive && dev.kbd_vhf.create_count == 1u);
    CHECK(dev.tp_vhf.alive && dev.tp_vhf.create_count == 1u);

    CHECK(sim_kmdf_d0_entry(&dev) == ASI_OK);
    CHECK(dev.io_active && spi_bus.cs_reset_count == 1u);
    sim_kmdf_d0_entry_post_irq(&dev);

    /* Enable Windows PTP mode while idle, then land a contact and request mode switch */
    bool neutral_req = false;
    uint8_t mode_ptp_init[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
    CHECK(asi_ptp_set_feature(&dev.ptp_features, ASI_PTP_REPORT_INPUT_MODE,
                              mode_ptp_init, sizeof(mode_ptp_init), false, &neutral_req) == ASI_OK);
    CHECK(!neutral_req && dev.ptp_features.input_mode == ASI_PTP_INPUT_MODE_PTP);

    /* Active PTP contact + pending mode switch right before S0ix */
    asi_mt_frame_t mt_f;
    asi_ptp_frame_t ptp_f;
    memset(&mt_f, 0, sizeof(mt_f));
    mt_f.count = 1u;
    mt_f.contacts[0] = (asi_mt_contact_t){ .x = 500, .y = 500, .touch_major = 400u, .confident = true };
    CHECK(asi_mt_tracker_update(&dev.mt_tracker, &mt_f, &ptp_f) == ASI_OK);
    CHECK(ptp_f.active_count == 1u);
    dev.contacts_active = true;

    uint8_t mode_mouse[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_MOUSE };
    CHECK(asi_ptp_set_feature(&dev.ptp_features, ASI_PTP_REPORT_INPUT_MODE,
                              mode_mouse, sizeof(mode_mouse), true, &neutral_req) == ASI_OK);
    CHECK(neutral_req && dev.ptp_features.mode_change_pending);

    /* D0ExitPreIrq emits PTP neutral release over live TrackpadVhf and completes mode switch */
    sim_kmdf_d0_exit_pre_irq(&dev);
    CHECK(!dev.io_active && !dev.contacts_active);
    CHECK(dev.tp_vhf.ptp_neutral_count == 1u);
    CHECK(!dev.ptp_features.mode_change_pending &&
          dev.ptp_features.input_mode == ASI_PTP_INPUT_MODE_MOUSE);
    CHECK(dev.kbd_vhf.alive && dev.tp_vhf.alive);
    CHECK(dev.kbd_vhf.delete_count == 0u && dev.tp_vhf.delete_count == 0u);

    /* D0Exit resets SPI transport without deleting VHF */
    sim_kmdf_d0_exit(&dev);
    CHECK(spi_bus.cs_reset_count == 2u);
    CHECK(dev.kbd_vhf.alive && dev.tp_vhf.alive);
    CHECK(dev.kbd_vhf.delete_count == 0u && dev.tp_vhf.delete_count == 0u);

    /* Wake from S0ix: idempotent SPI re-init, VHF untouched */
    CHECK(sim_kmdf_d0_entry(&dev) == ASI_OK);
    sim_kmdf_d0_entry_post_irq(&dev);
    CHECK(dev.io_active && spi_bus.cs_reset_count == 3u);
    CHECK(dev.kbd_vhf.create_count == 1u && dev.kbd_vhf.delete_count == 0u);
    CHECK(dev.tp_vhf.create_count == 1u && dev.tp_vhf.delete_count == 0u);

    /* Seamless PTP resume after wake */
    uint8_t mode_ptp[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
    CHECK(asi_ptp_set_feature(&dev.ptp_features, ASI_PTP_REPORT_INPUT_MODE,
                              mode_ptp, sizeof(mode_ptp), false, &neutral_req) == ASI_OK);
    CHECK(!neutral_req && dev.ptp_features.input_mode == ASI_PTP_INPUT_MODE_PTP);
    CHECK(asi_mt_tracker_update(&dev.mt_tracker, &mt_f, &ptp_f) == ASI_OK);
    CHECK(ptp_f.active_count == 1u);

    /* ReleaseHardware deletes both VHF handles cleanly */
    sim_kmdf_release_hardware(&dev);
    CHECK(!dev.kbd_vhf.alive && dev.kbd_vhf.delete_count == 1u);
    CHECK(!dev.tp_vhf.alive && dev.tp_vhf.delete_count == 1u);
}

/* ==========================================================================
 * Test 19: HID Sensor Collection Descriptors (1-Based NAry, 32-bit 0x0304, Standalone)
 * ========================================================================== */

static void verify_sensor_tlc_in_descriptor(const uint8_t *d, size_t desc_len,
                                            bool expect_als, bool expect_hinge)
{
    int depth = 0;
    uint32_t usage_page = 0u;
    uint32_t report_size = 0u;
    uint32_t report_count = 0u;
    int32_t logical_min = 0;
    int32_t logical_max = 0;
    int8_t unit_exp = 0;
    uint8_t report_id = 0u;

    uint32_t usages[16];
    size_t usage_cnt = 0u;
    uint32_t col_usage_stack[8];
    uint8_t  col_type_stack[8];
    memset(col_usage_stack, 0, sizeof(col_usage_stack));
    memset(col_type_stack, 0, sizeof(col_type_stack));

    bool found_sensor_app_tlc = false;
    bool found_als_phys = false;
    bool found_hinge_phys = false;
    bool found_als_sens_rel_pct = false;
    bool found_als_min_interval_u32 = false;
    bool found_als_illuminance = false;
    bool found_hinge_sens_abs = false;
    bool found_hinge_min_interval_u32 = false;
    bool found_hinge_angle = false;

    uint32_t feat_bits_10 = 0u, in_bits_10 = 0u;
    uint32_t feat_bits_11 = 0u, in_bits_11 = 0u;
    uint32_t nary_feat_count_10 = 0u, nary_in_count_10 = 0u;
    uint32_t nary_feat_count_11 = 0u, nary_in_count_11 = 0u;

    size_t pos = 0u;
    while (pos < desc_len) {
        uint8_t prefix = d[pos++];
        CHECK(prefix != 0xFEu);
        uint8_t sz_code = prefix & 0x03u;
        uint8_t sz = (sz_code == 3u) ? 4u : sz_code;
        uint8_t type = (prefix >> 2) & 0x03u;
        uint8_t tag  = (prefix >> 4) & 0x0Fu;
        CHECK(pos + sz <= desc_len);

        uint32_t uval = 0u;
        for (uint8_t b = 0u; b < sz; ++b) {
            uval |= ((uint32_t)d[pos + b]) << (8u * b);
        }
        int32_t sval = (int32_t)uval;
        if (sz == 1u && (uval & 0x80u)) {
            sval = (int32_t)(uval | 0xFFFFFF00u);
        } else if (sz == 2u && (uval & 0x8000u)) {
            sval = (int32_t)(uval | 0xFFFF0000u);
        }
        pos += sz;

        if (type == 1u) { /* Global */
            if (tag == 0u) {
                usage_page = uval;
            } else if (tag == 1u) {
                logical_min = sval;
            } else if (tag == 2u) {
                logical_max = sval;
            } else if (tag == 5u) {
                uint8_t nib = (uint8_t)(uval & 0x0Fu);
                unit_exp = (nib >= 8u) ? (int8_t)((int)nib - 16) : (int8_t)nib;
            } else if (tag == 7u) {
                report_size = uval;
            } else if (tag == 8u) {
                report_id = (uint8_t)uval;
            } else if (tag == 9u) {
                report_count = uval;
            }
        } else if (type == 2u) { /* Local */
            if (tag == 0u && usage_cnt < 16u) {
                usages[usage_cnt++] = uval;
            }
        } else if (type == 0u) { /* Main */
            if (tag == 10u) { /* Collection */
                uint32_t cu = (usage_cnt > 0u) ? usages[usage_cnt - 1u] : 0u;
                CHECK(depth < 8);
                col_usage_stack[depth] = cu;
                col_type_stack[depth]  = (uint8_t)uval;
                if (depth == 0 && usage_page == 0x20u && cu == 0x01u && uval == 0x01u) {
                    found_sensor_app_tlc = true;
                }
                if (depth == 1 && usage_page == 0x20u && uval == 0x00u) {
                    if (cu == 0x41u) {
                        found_als_phys = true;
                    } else if (cu == 0xE4u) {
                        found_hinge_phys = true;
                    }
                }
                depth++;
            } else if (tag == 12u) { /* End Collection */
                depth--;
                CHECK(depth >= 0);
            } else if (tag == 8u || tag == 11u) { /* Input (8) or Feature (11) */
                uint32_t bits = report_size * report_count;
                uint32_t primary_u = (usage_cnt > 0u) ? usages[0] : 0u;
                bool is_feature = (tag == 11u);
                bool in_nary_logical = (depth >= 3 && col_type_stack[depth - 1] == 0x02u);
                uint32_t nary_u = in_nary_logical ? col_usage_stack[depth - 1] : 0u;

                if (in_nary_logical &&
                    (report_id == ASI_SENSOR_ALS_REPORT_ID ||
                     report_id == ASI_SENSOR_HINGE_REPORT_ID)) {
                    /* All 5 NAry collections MUST be 1-based Array (HidSensorSpec.h) */
                    CHECK(logical_min == 1);
                    CHECK((uval & 0x02u) == 0u);
                    CHECK(report_size == 8u && report_count == 1u);
                    if (nary_u == 0x0309u) {
                        CHECK(logical_max == 3);
                    } else if (nary_u == 0x0316u || nary_u == 0x0319u || nary_u == 0x0202u) {
                        CHECK(logical_max == 6);
                    } else if (nary_u == 0x0201u) {
                        CHECK(logical_max == 7);
                    } else {
                        CHECK(0);
                    }
                }

                if (report_id == ASI_SENSOR_ALS_REPORT_ID) {
                    if (is_feature) {
                        feat_bits_10 += bits;
                        if (in_nary_logical) {
                            nary_feat_count_10++;
                        } else if (primary_u == 0xE4D1u) {
                            /* 0xE000 = ChangeSensRelPct (0x44D1 is Accuracy -> breaks SensorsHid.dll!) */
                            CHECK(unit_exp == -2 && report_size == 16u && logical_max == 10000);
                            found_als_sens_rel_pct = true;
                        } else if (primary_u == 0x44D1u) {
                            CHECK(0);
                        } else if (primary_u == 0x0304u) {
                            /* 32-bit Data, Var, Abs (0xB1, 0x02) — fixes WUDFRd 0xC0000003 */
                            CHECK((uval & 0x03u) == 0x02u);
                            CHECK(unit_exp == 0 && report_size == 32u &&
                                  logical_min == 0 && logical_max == 0x7FFFFFFF);
                            found_als_min_interval_u32 = true;
                        }
                    } else {
                        in_bits_10 += bits;
                        if (in_nary_logical) {
                            nary_in_count_10++;
                        } else if (primary_u == 0x04D1u) {
                            CHECK(unit_exp == 0 && report_size == 32u &&
                                  logical_min == 0 && logical_max == 100000);
                            found_als_illuminance = true;
                        }
                    }
                } else if (report_id == ASI_SENSOR_HINGE_REPORT_ID) {
                    if (is_feature) {
                        feat_bits_11 += bits;
                        if (in_nary_logical) {
                            nary_feat_count_11++;
                        } else if (primary_u == 0x15E1u) {
                            CHECK(unit_exp == -1 && report_size == 16u && logical_max == 1800);
                            found_hinge_sens_abs = true;
                        } else if (primary_u == 0x0304u) {
                            CHECK((uval & 0x03u) == 0x02u);
                            CHECK(unit_exp == 0 && report_size == 32u &&
                                  logical_min == 0 && logical_max == 0x7FFFFFFF);
                            found_hinge_min_interval_u32 = true;
                        }
                    } else {
                        in_bits_11 += bits;
                        if (in_nary_logical) {
                            nary_in_count_11++;
                        } else if (primary_u == 0x05E1u) {
                            CHECK(unit_exp == -1 && report_size == 16u &&
                                  logical_min == 0 && logical_max == 1800);
                            found_hinge_angle = true;
                        }
                    }
                }
            }
            usage_cnt = 0u;
        }
    }

    CHECK(depth == 0);
    CHECK(found_sensor_app_tlc);
    CHECK(found_als_phys == expect_als);
    CHECK(found_hinge_phys == expect_hinge);
    CHECK(found_als_sens_rel_pct == expect_als);
    CHECK(found_als_min_interval_u32 == expect_als);
    CHECK(found_als_illuminance == expect_als);
    CHECK(found_hinge_sens_abs == expect_hinge);
    CHECK(found_hinge_min_interval_u32 == expect_hinge);
    CHECK(found_hinge_angle == expect_hinge);

    /* Exact bit widths: Feature 0x10/0x11 = 112b (15B incl ID),
     * Input 0x10 = 48b (7B incl ID), Input 0x11 = 32b (5B incl ID) */
    CHECK(feat_bits_10 == (expect_als ? 112u : 0u));
    CHECK(in_bits_10   == (expect_als ?  48u : 0u));
    CHECK(feat_bits_11 == (expect_hinge ? 112u : 0u));
    CHECK(in_bits_11   == (expect_hinge ?  32u : 0u));
    CHECK(nary_feat_count_10 == (expect_als ? 4u : 0u));
    CHECK(nary_in_count_10   == (expect_als ? 2u : 0u));
    CHECK(nary_feat_count_11 == (expect_hinge ? 4u : 0u));
    CHECK(nary_in_count_11   == (expect_hinge ? 2u : 0u));
}

static void test_sensor_hid_descriptors_validation(void)
{
    size_t mtp_len = 0u;
    const uint8_t *mtp_desc = asi_hid_mtp_combo_get_descriptor(&mtp_len);
    CHECK(mtp_desc != NULL && mtp_len > 300u);
    verify_sensor_tlc_in_descriptor(mtp_desc, mtp_len, true, true);

    size_t spi_len = 0u;
    const uint8_t *spi_desc = asi_hid_spi_combo_get_descriptor(&spi_len);
    CHECK(spi_desc != NULL && spi_len > 200u);
    verify_sensor_tlc_in_descriptor(spi_desc, spi_len, true, true);

    /* Standalone optional SensorVhf descriptors (separate PDO from Keyboard/Trackpad) */
    size_t slen = 0u;
    const uint8_t *s_both = asi_hid_sensor_get_descriptor(ASI_SENSOR_MASK_ALL, &slen);
    CHECK(s_both != NULL && slen > 200u && s_both[0] == 0x05u && s_both[1] == 0x20u);
    verify_sensor_tlc_in_descriptor(s_both, slen, true, true);

    /* Hinge-only descriptor omits unavailable ALS collection when ALSL == 0xFFFFFFFF */
    const uint8_t *s_hinge = asi_hid_sensor_get_descriptor(ASI_SENSOR_MASK_HINGE, &slen);
    CHECK(s_hinge != NULL && slen > 100u && s_hinge[0] == 0x05u && s_hinge[1] == 0x20u);
    verify_sensor_tlc_in_descriptor(s_hinge, slen, false, true);

    /* ALS-only descriptor omits Hinge collection */
    const uint8_t *s_als = asi_hid_sensor_get_descriptor(ASI_SENSOR_MASK_ALS, &slen);
    CHECK(s_als != NULL && slen > 100u && s_als[0] == 0x05u && s_als[1] == 0x20u);
    verify_sensor_tlc_in_descriptor(s_als, slen, true, false);

    /* Mask 0 -> no SensorVhf PDO created */
    CHECK(asi_hid_sensor_get_descriptor(ASI_SENSOR_MASK_NONE, &slen) == NULL);
    CHECK(slen == 0u);

    /* Max InputReportByteLength per active sensor mask (zero-padding contract) */
    CHECK(asi_sensor_input_report_max_size(ASI_SENSOR_MASK_NONE) == 0u);
    CHECK(asi_sensor_input_report_max_size(ASI_SENSOR_MASK_ALS) == ASI_SENSOR_ALS_INPUT_REPORT_SIZE);
    CHECK(asi_sensor_input_report_max_size(ASI_SENSOR_MASK_HINGE) == ASI_SENSOR_HINGE_INPUT_REPORT_SIZE);
    CHECK(asi_sensor_input_report_max_size(ASI_SENSOR_MASK_ALL) == ASI_SENSOR_ALS_INPUT_REPORT_SIZE);
}

/* ==========================================================================
 * Test 20: HID Sensor Feature Get/Set, Input Reports, Sensitivity & 0xFFFFFFFF
 * ========================================================================== */

static void test_sensor_feature_input_and_sensitivity(void)
{
    asi_sensor_state_t st;
    uint8_t fbuf[ASI_SENSOR_FEATURE_REPORT_SIZE];
    size_t flen = 0u;

    /* Confirm 1-based Microsoft HidSensorSpec.h enum values */
    CHECK(ASI_SENSOR_FEATURE_REPORT_SIZE == 15u);
    CHECK(ASI_SENSOR_CONN_PC_INTEGRATED == 1u);
    CHECK(ASI_SENSOR_REPORTING_NO_EVENTS == 1u && ASI_SENSOR_REPORTING_ALL_EVENTS == 2u);
    CHECK(ASI_SENSOR_POWER_UNDEFINED == 1u && ASI_SENSOR_POWER_D0_FULL == 2u);
    CHECK(ASI_SENSOR_STATE_UNKNOWN == 1u && ASI_SENSOR_STATE_READY == 2u &&
          ASI_SENSOR_STATE_NOT_AVAILABLE == 3u);
    CHECK(ASI_SENSOR_EVENT_UNKNOWN == 1u && ASI_SENSOR_EVENT_DATA_UPDATED == 4u);

    asi_sensor_init(&st);

    /* 1. Default Feature Report 0x10 (ALS, 15 bytes with 32-bit MinReportInterval) */
    CHECK(asi_sensor_get_feature(&st, ASI_SENSOR_ALS_REPORT_ID, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(flen == ASI_SENSOR_FEATURE_REPORT_SIZE);
    CHECK(fbuf[0] == ASI_SENSOR_ALS_REPORT_ID);
    CHECK(fbuf[1] == ASI_SENSOR_CONN_PC_INTEGRATED);
    CHECK(fbuf[2] == ASI_SENSOR_REPORTING_ALL_EVENTS);
    CHECK(fbuf[3] == ASI_SENSOR_POWER_D0_FULL);
    CHECK(fbuf[4] == ASI_SENSOR_STATE_NOT_AVAILABLE);
    CHECK(asi_get_le32(fbuf + 5u) == 500u);
    CHECK(asi_get_le16(fbuf + 9u) == 500u);  /* 5.00% */
    CHECK(asi_get_le32(fbuf + 11u) == 100u); /* 32-bit MinReportInterval 100ms */

    /* 2. Default Feature Report 0x11 (Hinge Angle, 15 bytes with 32-bit MinReportInterval) */
    CHECK(asi_sensor_get_feature(&st, ASI_SENSOR_HINGE_REPORT_ID, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(flen == ASI_SENSOR_FEATURE_REPORT_SIZE);
    CHECK(fbuf[0] == ASI_SENSOR_HINGE_REPORT_ID);
    CHECK(fbuf[1] == ASI_SENSOR_CONN_PC_INTEGRATED);
    CHECK(fbuf[2] == ASI_SENSOR_REPORTING_ALL_EVENTS);
    CHECK(fbuf[3] == ASI_SENSOR_POWER_D0_FULL);
    CHECK(fbuf[4] == ASI_SENSOR_STATE_NOT_AVAILABLE);
    CHECK(asi_get_le32(fbuf + 5u) == 500u);
    CHECK(asi_get_le16(fbuf + 9u) == 10u);   /* 1.0 deg */
    CHECK(asi_get_le32(fbuf + 11u) == 100u);

    /* Error handling for GetFeature / SetFeature */
    CHECK(asi_sensor_get_feature(&st, 0x12u, fbuf, sizeof(fbuf), &flen) == ASI_ERR_PROTO);
    CHECK(asi_sensor_get_feature(&st, ASI_SENSOR_ALS_REPORT_ID, fbuf, 14u, &flen) == ASI_ERR_LENGTH);
    CHECK(asi_sensor_set_feature(&st, ASI_SENSOR_ALS_REPORT_ID, fbuf, 14u) == ASI_ERR_LENGTH);
    CHECK(asi_sensor_set_feature(&st, ASI_SENSOR_ALS_REPORT_ID, fbuf, sizeof(fbuf)) == ASI_ERR_PROTO); /* fbuf[0]==0x11 */

    /* 3. SetFeature updates writable fields, clamps interval/sensitivity, preserves RO props & ignores 0-based invalid enums */
    uint8_t set_als[ASI_SENSOR_FEATURE_REPORT_SIZE];
    memset(set_als, 0, sizeof(set_als));
    set_als[0] = ASI_SENSOR_ALS_REPORT_ID;
    set_als[1] = ASI_SENSOR_CONN_PC_EXTERNAL; /* Must be ignored (RO) */
    set_als[2] = ASI_SENSOR_REPORTING_THRESHOLD;
    set_als[3] = ASI_SENSOR_POWER_D0_FULL;
    set_als[4] = ASI_SENSOR_STATE_ERROR;      /* Must be ignored (RO) */
    asi_put_le32(set_als + 5u, 40u);          /* Below 100ms min -> clamps to 100ms */
    asi_put_le16(set_als + 9u, 20000u);       /* Above 10000 -> clamps to 10000 */
    asi_put_le32(set_als + 11u, 999u);        /* HW min interval -> preserved at 100ms */
    CHECK(asi_sensor_set_feature(&st, ASI_SENSOR_ALS_REPORT_ID, set_als, sizeof(set_als)) == ASI_OK);

    CHECK(asi_sensor_get_feature(&st, ASI_SENSOR_ALS_REPORT_ID, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(fbuf[1] == ASI_SENSOR_CONN_PC_INTEGRATED);
    CHECK(fbuf[2] == ASI_SENSOR_REPORTING_THRESHOLD);
    CHECK(fbuf[4] == ASI_SENSOR_STATE_NOT_AVAILABLE);
    CHECK(asi_get_le32(fbuf + 5u) == 100u);
    CHECK(asi_get_le16(fbuf + 9u) == 10000u);
    CHECK(asi_get_le32(fbuf + 11u) == 100u);

    /* 0-based invalid ReportingState/PowerState (0) must NOT overwrite valid 1-based state */
    set_als[2] = 0u;
    set_als[3] = 0u;
    CHECK(asi_sensor_set_feature(&st, ASI_SENSOR_ALS_REPORT_ID, set_als, sizeof(set_als)) == ASI_OK);
    CHECK(st.als_reporting_state == ASI_SENSOR_REPORTING_THRESHOLD);
    CHECK(st.als_power_state == ASI_SENSOR_POWER_D0_FULL);
    set_als[2] = ASI_SENSOR_REPORTING_THRESHOLD;
    set_als[3] = ASI_SENSOR_POWER_D0_FULL;

    /* Restore 5.00% ALS sensitivity & 250ms interval */
    asi_put_le32(set_als + 5u, 250u);
    asi_put_le16(set_als + 9u, 500u);
    CHECK(asi_sensor_set_feature(&st, ASI_SENSOR_ALS_REPORT_ID, set_als, sizeof(set_als)) == ASI_OK);
    CHECK(st.als_report_interval_ms == 250u && st.als_change_sens_rel_pct == 500u);

    /* 4. ALS Input Report formatting, 0xFFFFFFFF NotAvailable & 5.00% sensitivity gating */
    uint8_t als_in[ASI_SENSOR_ALS_INPUT_REPORT_SIZE];
    size_t in_len = 0u;

    /* Initially NotAvailable: 0xFFFFFFFF does NOT spam reports */
    CHECK(!asi_sensor_should_report_als(&st, ASI_SENSOR_VALUE_INVALID));
    CHECK(asi_sensor_build_als_input(&st, ASI_SENSOR_VALUE_INVALID,
                                     ASI_SENSOR_EVENT_POLL_RESPONSE, als_in, &in_len) == ASI_OK);
    CHECK(in_len == 7u && als_in[0] == 0x10u && als_in[1] == ASI_SENSOR_STATE_NOT_AVAILABLE &&
          als_in[2] == ASI_SENSOR_EVENT_POLL_RESPONSE && asi_get_le32(als_in + 3u) == 0u);

    /* First valid sample (1000 lux) always triggers report */
    CHECK(asi_sensor_should_report_als(&st, 1000u));
    CHECK(asi_sensor_build_als_input(&st, 1000u, ASI_SENSOR_EVENT_DATA_UPDATED,
                                     als_in, &in_len) == ASI_OK);
    CHECK(in_len == 7u && als_in[1] == ASI_SENSOR_STATE_READY &&
          als_in[2] == ASI_SENSOR_EVENT_DATA_UPDATED && asi_get_le32(als_in + 3u) == 1000u);

    /* 5.00% threshold around 1000 lux: +/-49 suppressed, +/-50 reported */
    CHECK(!asi_sensor_should_report_als(&st, 1000u));
    CHECK(!asi_sensor_should_report_als(&st, 1049u));
    CHECK(!asi_sensor_should_report_als(&st,  951u));
    CHECK(asi_sensor_should_report_als(&st, 1050u));
    CHECK(asi_sensor_should_report_als(&st,  950u));

    /* Clamping above 100000 lux & transition Ready -> NotAvailable -> Ready */
    CHECK(asi_sensor_build_als_input(&st, 250000u, ASI_SENSOR_EVENT_DATA_UPDATED,
                                     als_in, &in_len) == ASI_OK);
    CHECK(asi_get_le32(als_in + 3u) == 100000u);
    CHECK(asi_sensor_should_report_als(&st, ASI_SENSOR_VALUE_INVALID)); /* Ready -> NotAvail */
    CHECK(asi_sensor_build_als_input(&st, ASI_SENSOR_VALUE_INVALID,
                                     ASI_SENSOR_EVENT_STATE_CHANGED, als_in, &in_len) == ASI_OK);
    CHECK(als_in[1] == ASI_SENSOR_STATE_NOT_AVAILABLE);
    CHECK(!asi_sensor_should_report_als(&st, ASI_SENSOR_VALUE_INVALID)); /* No spam */

    /* Zero lux -> 1 lux edge case (no divide-by-zero) */
    CHECK(asi_sensor_build_als_input(&st, 0u, ASI_SENSOR_EVENT_DATA_UPDATED, als_in, &in_len) == ASI_OK);
    CHECK(!asi_sensor_should_report_als(&st, 0u));
    CHECK(asi_sensor_should_report_als(&st, 1u));

    /* 5. Hinge Angle Input Report formatting, 0xFFFFFFFF & 1.0 deg sensitivity gating */
    uint8_t hinge_in[ASI_SENSOR_HINGE_INPUT_REPORT_SIZE];
    CHECK(!asi_sensor_should_report_hinge(&st, ASI_SENSOR_VALUE_INVALID));
    CHECK(asi_sensor_build_hinge_input(&st, ASI_SENSOR_VALUE_INVALID,
                                       ASI_SENSOR_EVENT_POLL_RESPONSE, hinge_in, &in_len) == ASI_OK);
    CHECK(in_len == 5u && hinge_in[0] == 0x11u && hinge_in[1] == ASI_SENSOR_STATE_NOT_AVAILABLE &&
          hinge_in[2] == ASI_SENSOR_EVENT_POLL_RESPONSE && asi_get_le16(hinge_in + 3u) == 0u);

    /* First valid sample: 112.5 deg (1125 ddeg) */
    CHECK(asi_sensor_should_report_hinge(&st, 1125u));
    CHECK(asi_sensor_build_hinge_input(&st, 1125u, ASI_SENSOR_EVENT_DATA_UPDATED,
                                       hinge_in, &in_len) == ASI_OK);
    CHECK(in_len == 5u && hinge_in[1] == ASI_SENSOR_STATE_READY &&
          asi_get_le16(hinge_in + 3u) == 1125u);

    /* 1.0 deg (10 ddeg) threshold: +/-9 suppressed, +/-10 reported */
    CHECK(!asi_sensor_should_report_hinge(&st, 1125u));
    CHECK(!asi_sensor_should_report_hinge(&st, 1134u));
    CHECK(!asi_sensor_should_report_hinge(&st, 1116u));
    CHECK(asi_sensor_should_report_hinge(&st, 1135u));
    CHECK(asi_sensor_should_report_hinge(&st, 1115u));

    /* Clamping above 180.0 deg (1800) */
    CHECK(asi_sensor_build_hinge_input(&st, 2400u, ASI_SENSOR_EVENT_DATA_UPDATED,
                                       hinge_in, &in_len) == ASI_OK);
    CHECK(asi_get_le16(hinge_in + 3u) == 1800u);

    /* 6. ReportingState = NO_EVENTS and PowerState != D0 suppress async reports */
    st.als_reporting_state = ASI_SENSOR_REPORTING_NO_EVENTS;
    CHECK(!asi_sensor_should_report_als(&st, 50000u));
    st.als_reporting_state = ASI_SENSOR_REPORTING_ALL_EVENTS;
    st.als_power_state = ASI_SENSOR_POWER_D4_OFF;
    CHECK(!asi_sensor_should_report_als(&st, 50000u));

    st.hinge_reporting_state = ASI_SENSOR_REPORTING_NO_EVENTS_WAKE;
    CHECK(!asi_sensor_should_report_hinge(&st, 900u));
    st.hinge_reporting_state = ASI_SENSOR_REPORTING_ALL_EVENTS;
    st.hinge_power_state = ASI_SENSOR_POWER_D3_SLEEP;
    CHECK(!asi_sensor_should_report_hinge(&st, 900u));
}

/* ==========================================================================
 * Test 21: J413 (Mac14,2) Trackpad Geometry & Real DockChannel LED TX Packet
 * ========================================================================== */

static void test_j413_trackpad_dims_and_dock_led_packet(void)
{
    /* 1. J413 (Mac14,2, MacBook Air M2) 115mm x 76mm trackpad dimensions */
    asi_trackpad_dims_t j413_dims;
    asi_trackpad_axes_t j413_axes;
    uint8_t ptp_desc[ASI_PTP_DESCRIPTOR_SIZE];
    size_t desc_len = 0u;

    asi_trackpad_dims_j413_defaults(&j413_dims);
    CHECK(j413_dims.valid);
    CHECK(j413_dims.width_hundredths_mm == 11500u);
    CHECK(j413_dims.height_hundredths_mm == 7600u);
    CHECK(j413_dims.min_x == -6400 && j413_dims.max_x == 6400);
    CHECK(j413_dims.min_y == -200 && j413_dims.max_y == 7500);

    CHECK(asi_trackpad_axes_from_dims(&j413_dims, &j413_axes) == ASI_OK);
    CHECK(j413_axes.x.physical_max == 453); /* 115.00 mm ~= 4.53 in */
    CHECK(j413_axes.y.physical_max == 299); /*  76.00 mm ~= 2.99 in */
    CHECK(asi_ptp_build_descriptor(&j413_axes, ptp_desc, sizeof(ptp_desc), &desc_len) == ASI_OK);
    CHECK(desc_len == ASI_PTP_DESCRIPTOR_SIZE);
    CHECK(asi_get_le32(ptp_desc + 68u) == 453u);
    CHECK(asi_get_le32(ptp_desc + 89u) == 299u);

    /* 2. Real Apple DockChannel-HID 24-byte Caps Lock LED TX packet & checksum
     *    (Asahi Linux dockchannel-hid.c: ch=0x11 CMD, sub_flags=0x40 OUT|SET) */
    uint8_t pkt[ASI_REAL_DCHID_LED_PKT_SIZE];
    CHECK(asi_dchid_build_real_led_packet(ASI_HID_LED_CAPS_LOCK | 0xE0u, pkt) == ASI_OK);
    CHECK(pkt[0] == 8u);                                /* hdr_len */
    CHECK(pkt[1] == ASI_REAL_DCHID_CH_CMD);             /* channel 0x11 CMD */
    CHECK(asi_get_le16(pkt + 2u) == 12u);               /* pkt_len = 8 sub_hdr + 4 aligned payload */
    CHECK(pkt[4] == 0u);                                /* seq = 0 */
    CHECK(pkt[5] == ASI_REAL_DCHID_IF_KBD);             /* iface 2 KEYBOARD */
    CHECK(pkt[8] == ASI_REAL_DCHID_FLAGS_SET_OUTPUT);   /* flags = 0x40 (HID_OUTPUT_REPORT<<6 | SET) */
    CHECK(asi_get_le16(pkt + 10u) == 2u);               /* sub_len = 2 */
    CHECK(pkt[16] == ASI_KBD_REPORT_ID);                /* Report ID 0x01 */
    CHECK(pkt[17] == ASI_HID_LED_CAPS_LOCK);            /* Stray high bits masked */

    /* Verify ones'-complement LE32 word sum across all 24 bytes == 0xFFFFFFFF */
    uint32_t word_sum = 0u;
    for (size_t i = 0u; i < sizeof(pkt); i += 4u) {
        word_sum += asi_get_le32(pkt + i);
    }
    CHECK(word_sum == 0xFFFFFFFFu);

    /* Caps Lock OFF packet also validates checksum */
    CHECK(asi_dchid_build_real_led_packet(0u, pkt) == ASI_OK);
    CHECK(pkt[1] == ASI_REAL_DCHID_CH_CMD);
    CHECK(pkt[8] == ASI_REAL_DCHID_FLAGS_SET_OUTPUT);
    CHECK(pkt[17] == 0u);
    word_sum = 0u;
    for (size_t i = 0u; i < sizeof(pkt); i += 4u) {
        word_sum += asi_get_le32(pkt + i);
    }
    CHECK(word_sum == 0xFFFFFFFFu);
    CHECK(asi_dchid_build_real_led_packet(0u, NULL) == ASI_ERR_ARG);
}

/* ==========================================================================
 * Test 22: MTP 0x75 -> 5-Finger Windows 11 PTP Translation & Fn+F5/F6 BLKB
 * ========================================================================== */

static void test_mtp75_to_5finger_ptp_translation_and_kbd_backlight(void)
{
    /* --- Part A: Live M2 MTP_REPORT_ID=0x75 -> 5-Finger Windows 11 PTP --- */
    asi_trackpad_dims_t j413_dims;
    asi_trackpad_axes_t j413_axes;
    asi_ptp_feature_state_t feat;
    asi_mt_tracker_t tracker;
    bool neutral_req = false;

    asi_trackpad_dims_j413_defaults(&j413_dims);
    CHECK(asi_trackpad_axes_from_dims(&j413_dims, &j413_axes) == ASI_OK);
    asi_ptp_feature_init(&feat);
    asi_mt_tracker_reset(&tracker);

    /* Enable Windows 11 Precision Touchpad Input Mode (3) */
    uint8_t set_ptp[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
    CHECK(asi_ptp_set_feature(&feat, ASI_PTP_REPORT_INPUT_MODE,
                              set_ptp, sizeof(set_ptp), false, &neutral_req) == ASI_OK);
    CHECK(!neutral_req && feat.input_mode == ASI_PTP_INPUT_MODE_PTP);

    /* Build 8-slot live M2 MTP 0x75 frame (real bottom-origin J413 Y in [-200..+7500]):
     *   slot 0: valid touch at bottom-left (-6400, -200) -> X=0, Y_ptp=4095, Conf=1, Tip=1
     *   slot 1: lifted (major=0) -> skipped
     *   slot 2: hover=2 (<3) -> skipped
     *   slot 3: valid touch at top-right (+6400, +7500) -> X=4095, Y_ptp=0, Conf=1, Tip=1
     *   slot 4: valid touch at center (0, +3650) -> X=2048, Y_ptp=2047, Conf=1, Tip=1
     *   slot 5: palm by major (2400) -> Conf=0, Tip=1
     *   slot 6: palm by contact_type==7 -> Conf=0, Tip=1
     *   slot 7: 6th active touch -> tracked internally, suppressed beyond 5 PTP IDs */
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + 8u * ASI_MTP75_FINGER_STRIDE];
    mtp75_init_frame(pkt, sizeof(pkt), 8u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -6400,  -200,  600);
    mtp75_set_finger(pkt, 1u, 4u, 0u,   100,   100,    0); /* lifted -> skipped */
    mtp75_set_finger(pkt, 2u, 2u, 0u,   200,   200,  600); /* hover  -> skipped */
    mtp75_set_finger(pkt, 3u, 5u, 0u,  6400,  7500,  650);
    mtp75_set_finger(pkt, 4u, 3u, 0u,     0,  3650,  700);
    mtp75_set_finger(pkt, 5u, 4u, 0u, -2500,  5000, 2400); /* palm major */
    mtp75_set_finger(pkt, 6u, 4u, 7u,  2500,  1500,  600); /* palm ctype=7 */
    mtp75_set_finger(pkt, 7u, 4u, 0u,  1000,  4500,  550); /* 6th active touch */

    asi_mt_frame_t mt_direct;
    asi_mt_frame_t mt_auto;
    CHECK(asi_mt_decode_mtp75_frame(pkt, sizeof(pkt), &mt_direct) == ASI_OK);
    CHECK(asi_mt_decode_mtp_frame(pkt, sizeof(pkt), &mt_auto) == ASI_OK);
    CHECK(mt_auto.button && mt_auto.count == 6u);
    CHECK(mt_direct.button == mt_auto.button && mt_direct.count == mt_auto.count);
    CHECK(mt_auto.contacts[0].confident && mt_auto.contacts[1].confident &&
          mt_auto.contacts[2].confident);
    CHECK(!mt_auto.contacts[3].confident && !mt_auto.contacts[4].confident);
    CHECK(mt_auto.contacts[5].confident);

    /* Feed into 5-finger Hungarian tracker -> Windows 11 35-byte PTP input report */
    asi_ptp_frame_t ptp;
    uint8_t ptp_rep[ASI_PTP_INPUT_REPORT_SIZE];
    size_t ptp_len = 0u;
    CHECK(asi_mt_tracker_update(&tracker, &mt_auto, &ptp) == ASI_OK);
    CHECK(ptp.button && ptp.count == 5u && ptp.active_count == 5u && ptp.suppressed_count == 1u);

    CHECK(asi_ptp_encode_input(&j413_axes, &ptp, 0x2345u, &feat,
                               ptp_rep, sizeof(ptp_rep), &ptp_len) == ASI_OK);
    CHECK(ptp_len == ASI_PTP_INPUT_REPORT_SIZE);
    CHECK(ptp_rep[0] == ASI_PTP_REPORT_INPUT);
    /* Contact 0: Conf=1, Tip=1 (0x03), ID=0, X=0, Y=4095 */
    CHECK(ptp_rep[1] == 0x03u && ptp_rep[2] == 0u &&
          asi_get_le16(ptp_rep + 3u) == 0u && asi_get_le16(ptp_rep + 5u) == 4095u);
    /* Contact 1: Conf=1, Tip=1 (0x03), ID=1, X=4095, Y=0 */
    CHECK(ptp_rep[7] == 0x03u && ptp_rep[8] == 1u &&
          asi_get_le16(ptp_rep + 9u) == 4095u && asi_get_le16(ptp_rep + 11u) == 0u);
    /* Contact 2: Conf=1, Tip=1 (0x03), ID=2, X=2048, Y=2047 */
    CHECK(ptp_rep[13] == 0x03u && ptp_rep[14] == 2u &&
          asi_get_le16(ptp_rep + 15u) == 2048u && asi_get_le16(ptp_rep + 17u) == 2047u);
    /* Contact 3 (palm major): Conf=0, Tip=1 (0x02), ID=3 */
    CHECK(ptp_rep[19] == 0x02u && ptp_rep[20] == 3u);
    /* Contact 4 (palm ctype=7): Conf=0, Tip=1 (0x02), ID=4 */
    CHECK(ptp_rep[25] == 0x02u && ptp_rep[26] == 4u);
    /* ScanTime, ContactCount == 5, Button == 1 */
    CHECK(asi_get_le16(ptp_rep + 31u) == 0x2345u);
    CHECK(ptp_rep[33] == 5u && ptp_rep[34] == 1u);

    /* Frame 2: Lift contact 0 + release click -> ID 0 emits tip-up (0x01), IDs 1..4 stay persistent */
    uint8_t pkt2[ASI_MTP75_HEADER_SIZE + 5u * ASI_MTP75_FINGER_STRIDE];
    mtp75_init_frame(pkt2, sizeof(pkt2), 5u, false);
    mtp75_set_finger(pkt2, 0u, 5u, 0u,  6350,  7450,  650);
    mtp75_set_finger(pkt2, 1u, 3u, 0u,    20,  3630,  700);
    mtp75_set_finger(pkt2, 2u, 4u, 0u, -2490,  4990, 2400);
    mtp75_set_finger(pkt2, 3u, 4u, 7u,  2490,  1510,  600);
    mtp75_set_finger(pkt2, 4u, 4u, 0u,  1010,  4510,  550);
    CHECK(asi_mt_decode_mtp_frame(pkt2, sizeof(pkt2), &mt_auto) == ASI_OK);
    CHECK(asi_mt_tracker_update(&tracker, &mt_auto, &ptp) == ASI_OK);
    CHECK(asi_ptp_encode_input(&j413_axes, &ptp, 0x2355u, &feat,
                               ptp_rep, sizeof(ptp_rep), &ptp_len) == ASI_OK);
    CHECK(ptp_rep[1] == 0x01u && ptp_rep[2] == 0u); /* ID 0 tip-up release */
    CHECK(ptp_rep[7] == 0x03u && ptp_rep[8] == 1u); /* ID 1 persistent */
    CHECK(ptp_rep[33] == 5u && ptp_rep[34] == 0u);  /* Button released */

    /* Negative MTP 0x75 checks */
    CHECK(asi_mt_decode_mtp75_frame(pkt, ASI_MTP75_HEADER_SIZE - 1u, &mt_auto) == ASI_ERR_LENGTH);
    uint8_t bad_pkt[ASI_MTP75_HEADER_SIZE];
    memset(bad_pkt, 0, sizeof(bad_pkt));
    bad_pkt[0] = 0x74u;
    CHECK(asi_mt_decode_mtp75_frame(bad_pkt, sizeof(bad_pkt), &mt_auto) == ASI_ERR_PROTO);

    /* --- Part B: Fn+F5/F6 -> Keyboard Backlight BLKB (0..100% in 10% steps) --- */
    asi_kbd_state_t kbd;
    asi_kbd_state_init(&kbd);
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];

    /* Plain F5 / F6 without Fn pass through as F5/F6 with ZERO backlight step */
    uint8_t plain_f56[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F5, ASI_HID_KEY_F6, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, plain_f56, sizeof(plain_f56), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_F5 && krep[4] == ASI_HID_KEY_F6);
    CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);

    uint8_t empty[10] = { 0x01u, 0u, 0u, 0, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    /* Fn+F6 pressed -> F6 suppressed, single rising-edge +1 step */
    uint8_t fn_f6[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F6, 0, 0, 0, 0, 0, 0x01u };
    CHECK(asi_hid_kbd_translate(&kbd, fn_f6, sizeof(fn_f6), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE);
    CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_UP);
    CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);

    /* Holding Fn+F6 (or releasing Fn before F6) -> stays suppressed & no duplicate step */
    uint8_t f6_fn_up[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F6, 0, 0, 0, 0, 0, 0x00u };
    CHECK(asi_hid_kbd_translate(&kbd, f6_fn_up, sizeof(f6_fn_up), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE);
    CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);

    /* Release, then press Fn+F5 -> F5 suppressed, single rising-edge -1 step */
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    uint8_t fn_f5[10] = { 0x01u, 0u, 0u, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x01u };
    CHECK(asi_hid_kbd_translate(&kbd, fn_f5, sizeof(fn_f5), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE);
    CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_DOWN);
    CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);

    /* Verify exact 0..100% in 10% steps mapped to EL2 BLKB 0..255 PWM & clean clamping */
    static const uint32_t k_expected_bl[11] = {
        0u, 26u, 51u, 77u, 102u, 128u, 153u, 179u, 204u, 230u, 255u
    };
    uint32_t bl = 0u;
    for (int i = 1; i <= 10; ++i) {
        bl = asi_kbd_backlight_step_level255(bl, ASI_KBD_BL_STEP_UP);
        CHECK(bl == k_expected_bl[i]);
    }
    /* Clamp cleanly at 100% (255) */
    CHECK(asi_kbd_backlight_step_level255(bl, ASI_KBD_BL_STEP_UP) == 255u);
    for (int i = 9; i >= 0; --i) {
        bl = asi_kbd_backlight_step_level255(bl, ASI_KBD_BL_STEP_DOWN);
        CHECK(bl == k_expected_bl[i]);
    }
    /* Clamp cleanly at 0% (0) */
    CHECK(asi_kbd_backlight_step_level255(bl, ASI_KBD_BL_STEP_DOWN) == 0u);
    /* Off-grid level (64 ~= 25%) snaps cleanly to 30% (77) up and 20% (51) down */
    CHECK(asi_kbd_backlight_step_level255(64u, ASI_KBD_BL_STEP_UP) == 77u);
    CHECK(asi_kbd_backlight_step_level255(64u, ASI_KBD_BL_STEP_DOWN) == 51u);
}

/* ==========================================================================
 * Test 23: J413 Full-Height Upward Re-Swipe, Clean Lift, Monotonic ScanTime
 *          & PTP HID Descriptor Global-Item Isolation Regression Suite
 * ========================================================================== */

static void test_ptp_j413_upward_reswipe_lift_scantime_and_descriptor(void)
{
    /* 1. Verify patched 638-byte PTP descriptor resets Unit/UnitExp/PhysMax cleanly */
    asi_trackpad_dims_t j413_dims;
    asi_trackpad_axes_t j413_axes;
    uint8_t ptp_desc[ASI_PTP_DESCRIPTOR_SIZE];
    size_t desc_len = 0u;

    asi_trackpad_dims_j413_defaults(&j413_dims);
    CHECK(asi_trackpad_axes_from_dims(&j413_dims, &j413_axes) == ASI_OK);
    CHECK(asi_ptp_build_descriptor(&j413_axes, ptp_desc, sizeof(ptp_desc), &desc_len) == ASI_OK);
    CHECK(desc_len == ASI_PTP_DESCRIPTOR_SIZE);

    {
        size_t pos = 0u;
        int depth = 0;
        uint32_t g_up = 0u, g_unit = 0u;
        int32_t g_pmin = 0, g_pmax = 0, g_uexp = 0;
        uint32_t local_u[8];
        size_t local_cnt = 0u;
        uint32_t x_seen = 0u, y_seen = 0u, scan_seen = 0u, cnt_seen = 0u, btn_seen = 0u;

        while (pos < desc_len) {
            uint8_t b = ptp_desc[pos++];
            size_t sz = (b & 3u) == 3u ? 4u : (size_t)(b & 3u);
            uint8_t typ = (b >> 2) & 3u;
            uint8_t tag = (b >> 4) & 0x0Fu;
            uint32_t uval = 0u;
            int32_t sval = 0;
            CHECK(pos + sz <= desc_len);
            for (size_t k = 0u; k < sz; ++k) {
                uval |= ((uint32_t)ptp_desc[pos + k] << (k * 8u));
            }
            if (sz == 1u) {
                sval = (int32_t)(int8_t)uval;
            } else if (sz == 2u) {
                sval = (int32_t)(int16_t)uval;
            } else if (sz == 4u) {
                sval = (int32_t)uval;
            }
            pos += sz;

            if (typ == 1u) {
                if (tag == 0u) {
                    g_up = uval;
                } else if (tag == 3u) {
                    g_pmin = sval;
                } else if (tag == 4u) {
                    g_pmax = sval;
                } else if (tag == 5u) {
                    g_uexp = ((uval & 0x08u) != 0u) ? ((int32_t)(uval & 0x0Fu) - 16) : (int32_t)(uval & 0x0Fu);
                } else if (tag == 6u) {
                    g_unit = uval;
                }
            } else if (typ == 2u) {
                if (tag == 0u && local_cnt < 8u) {
                    local_u[local_cnt++] = uval;
                }
            } else if (typ == 0u) {
                if (tag == 10u) {
                    depth++;
                } else if (tag == 12u) {
                    depth--;
                } else if (tag == 8u || tag == 11u) {
                    uint32_t u0 = (local_cnt > 0u) ? local_u[0] : 0u;
                    if (g_up == 0x01u && u0 == 0x30u) {
                        CHECK(g_unit == 0x13u && g_uexp == -2 && g_pmin == 0 && g_pmax == 453);
                        x_seen++;
                    } else if (g_up == 0x01u && u0 == 0x31u) {
                        CHECK(g_unit == 0x13u && g_uexp == -2 && g_pmin == 0 && g_pmax == 299);
                        y_seen++;
                    } else if (g_up == 0x0Du && u0 == 0x56u) {
                        CHECK(g_unit == 0x1001u && g_uexp == -4 && g_pmin == 0 && g_pmax == 65535);
                        scan_seen++;
                    } else if (g_up == 0x0Du && u0 == 0x54u) {
                        CHECK(g_unit == 0u && g_uexp == 0 && g_pmin == 0 && g_pmax == 0);
                        cnt_seen++;
                    } else if (g_up == 0x09u && u0 == 0x01u) {
                        CHECK(g_unit == 0u && g_uexp == 0 && g_pmin == 0 && g_pmax == 0);
                        btn_seen++;
                    } else if (local_cnt > 0u) {
                        /* Confidence, TipSwitch, ContactId & all Feature reports MUST be unitless */
                        CHECK(g_unit == 0u && g_uexp == 0 && g_pmin == 0 && g_pmax == 0);
                    }
                }
                local_cnt = 0u;
            }
        }
        CHECK(depth == 0);
        CHECK(x_seen == 5u && y_seen == 5u && scan_seen == 1u && cnt_seen == 1u && btn_seen == 1u);
    }

    /* 2. Repeated full-height upward swipe -> lift -> re-touch at bottom -> upward swipe */
    asi_mt_tracker_t tracker;
    asi_ptp_feature_state_t feat;
    bool neutral_req = false;
    uint16_t last_scan = 0u;
    bool have_scan = false;

    asi_mt_tracker_reset(&tracker);
    asi_ptp_feature_init(&feat);
    {
        uint8_t set_ptp[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
        CHECK(asi_ptp_set_feature(&feat, ASI_PTP_REPORT_INPUT_MODE,
                                  set_ptp, sizeof(set_ptp), false, &neutral_req) == ASI_OK);
    }

    /* Three consecutive upward swipes across the full real J413 Y span (-200..+7500) */
    static const int16_t k_swipe_y[6] = { -200, 1300, 2800, 4400, 6000, 7500 };
    uint16_t prev_scan_emitted = 0u;

    for (uint8_t swipe = 0u; swipe < 3u; ++swipe) {
        uint8_t expected_id = swipe; /* Round-robin 0 -> 1 -> 2 avoids ID collision on fast re-swipe */
        uint16_t prev_y_ptp = 0xFFFFu;
        uint16_t last_x_ptp = 0u;
        uint16_t last_y_ptp = 0u;

        for (size_t s = 0u; s < 6u; ++s) {
            uint8_t pkt[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
            asi_mt_frame_t mt;
            asi_ptp_frame_t ptp;
            uint8_t rep[ASI_PTP_INPUT_REPORT_SIZE];
            size_t rlen = 0u;

            mtp75_init_frame(pkt, sizeof(pkt), 1u, false);
            mtp75_set_finger(pkt, 0u, (s == 0u) ? 3u : 4u, 2u, 0, k_swipe_y[s], 650);
            CHECK(asi_mt_decode_mtp75_frame(pkt, sizeof(pkt), &mt) == ASI_OK);
            CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
            CHECK(asi_ptp_frame_should_emit(&tracker, &ptp));

            /* Simulate FIFO burst with identical raw QPC timestamp -> ScanTime MUST advance */
            uint16_t scan = asi_ptp_advance_scan_time((uint16_t)(1000u + swipe * 50u),
                                                      &last_scan, &have_scan);
            if (swipe > 0u || s > 0u) {
                CHECK((uint16_t)(scan - prev_scan_emitted) >= 1u);
            }
            prev_scan_emitted = scan;

            CHECK(asi_ptp_encode_input(&j413_axes, &ptp, scan, &feat,
                                       rep, sizeof(rep), &rlen) == ASI_OK);
            CHECK(rlen == ASI_PTP_INPUT_REPORT_SIZE);
            CHECK(rep[1] == 0x03u);         /* Confidence=1, TipSwitch=1 */
            CHECK(rep[2] == expected_id);   /* Stable ContactId across entire swipe */
            CHECK(rep[33] == 1u);           /* ContactCount=1 */

            uint16_t x_ptp = asi_get_le16(rep + 3u);
            uint16_t y_ptp = asi_get_le16(rep + 5u);
            CHECK(x_ptp == 2048u);
            /* Strictly decreasing Windows Y (moving UP) with zero midpoint clamping above +3420! */
            CHECK(y_ptp < prev_y_ptp);
            prev_y_ptp = y_ptp;
            last_x_ptp = x_ptp;
            last_y_ptp = y_ptp;
        }
        CHECK(last_y_ptp == 0u); /* Reached top edge (+7000) cleanly without wrapping */

        /* Finger lift (hover=6 / after-lift -> 0 active contacts): MUST emit TipSwitch=0 release */
        {
            uint8_t lift_pkt[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
            asi_mt_frame_t mt;
            asi_ptp_frame_t ptp;
            uint8_t rep[ASI_PTP_INPUT_REPORT_SIZE];
            size_t rlen = 0u;

            mtp75_init_frame(lift_pkt, sizeof(lift_pkt), 1u, false);
            mtp75_set_finger(lift_pkt, 0u, 6u, 2u, 0, 7500, 650);
            CHECK(asi_mt_decode_mtp75_frame(lift_pkt, sizeof(lift_pkt), &mt) == ASI_OK);
            CHECK(mt.count == 0u);
            CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
            CHECK(ptp.count == 1u && ptp.active_count == 0u);
            CHECK(asi_ptp_frame_should_emit(&tracker, &ptp));

            uint16_t scan = asi_ptp_advance_scan_time((uint16_t)(1000u + swipe * 50u),
                                                      &last_scan, &have_scan);
            CHECK((uint16_t)(scan - prev_scan_emitted) >= 1u);
            prev_scan_emitted = scan;

            CHECK(asi_ptp_encode_input(&j413_axes, &ptp, scan, &feat,
                                       rep, sizeof(rep), &rlen) == ASI_OK);
            CHECK(rep[1] == 0x01u);             /* Confidence=1, TipSwitch=0 */
            CHECK(rep[2] == expected_id);       /* Exact same ContactId as swipe */
            CHECK(asi_get_le16(rep + 3u) == last_x_ptp);
            CHECK(asi_get_le16(rep + 5u) == last_y_ptp);
            CHECK(rep[33] == 1u);               /* ContactCount=1 (NOT 0!) */
        }

        /* Trailing empty 0-finger MTP frames MUST NOT emit spurious ContactCount=0 packets */
        for (uint8_t idle = 0u; idle < 3u; ++idle) {
            uint8_t idle_pkt[ASI_MTP75_HEADER_SIZE];
            asi_mt_frame_t mt;
            asi_ptp_frame_t ptp;

            mtp75_init_frame(idle_pkt, sizeof(idle_pkt), 0u, false);
            CHECK(asi_mt_decode_mtp75_frame(idle_pkt, sizeof(idle_pkt), &mt) == ASI_OK);
            CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
            CHECK(ptp.count == 0u);
            CHECK(!asi_ptp_frame_should_emit(&tracker, &ptp));
        }
    }

    /* 3. Missed 0-finger lift frame resilience: instant top (+6800) -> bottom (+100)
     *    re-touch MUST NOT reuse old ContactId; must emit TipSwitch=0 (old) + TipSwitch=1 (new)! */
    {
        uint8_t p_top[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
        uint8_t p_bot[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
        asi_mt_frame_t mt;
        asi_ptp_frame_t ptp;

        mtp75_init_frame(p_top, sizeof(p_top), 1u, false);
        mtp75_set_finger(p_top, 0u, 4u, 2u, 0, 6800, 650);
        CHECK(asi_mt_decode_mtp75_frame(p_top, sizeof(p_top), &mt) == ASI_OK);
        CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
        CHECK(ptp.count == 1u && ptp.contacts[0].tip == true);
        uint8_t old_id = ptp.contacts[0].id;

        mtp75_init_frame(p_bot, sizeof(p_bot), 1u, false);
        mtp75_set_finger(p_bot, 0u, 3u, 2u, 0, 100, 650);
        CHECK(asi_mt_decode_mtp75_frame(p_bot, sizeof(p_bot), &mt) == ASI_OK);
        CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
        CHECK(ptp.count == 2u && ptp.active_count == 1u);

        bool saw_old_lift = false;
        bool saw_new_down = false;
        for (uint8_t i = 0u; i < ptp.count; ++i) {
            if (ptp.contacts[i].id == old_id) {
                CHECK(ptp.contacts[i].tip == false && ptp.contacts[i].y == 6800);
                saw_old_lift = true;
            } else {
                CHECK(ptp.contacts[i].tip == true && ptp.contacts[i].y == 100);
                saw_new_down = true;
            }
        }
        CHECK(saw_old_lift && saw_new_down);
    }

    /* 4. ScanTime uint16_t wraparound stays monotonic */
    {
        uint16_t ls = 0xFFFEu;
        bool hl = true;
        CHECK(asi_ptp_advance_scan_time(0xFFFEu, &ls, &hl) == 0xFFFFu);
        CHECK(asi_ptp_advance_scan_time(0xFFFFu, &ls, &hl) == 0x0000u);
        CHECK(asi_ptp_advance_scan_time(0x0000u, &ls, &hl) == 0x0001u);
        CHECK(asi_ptp_advance_scan_time(0x0050u, &ls, &hl) == 0x0050u);
    }
}

/* ==========================================================================
 * Test 24: Real DockChannel Non-Blocking Streaming RX, 0xD9 Query & Resync
 * ========================================================================== */

static size_t build_real_dchid_wire_pkt(uint8_t channel, uint8_t seq, uint8_t iface,
                                        uint8_t sub_flags, uint32_t retcode,
                                        const uint8_t *payload, uint16_t sub_len,
                                        uint8_t *out, size_t out_cap)
{
    size_t padded = ((size_t)sub_len + 3u) & ~(size_t)3u;
    size_t pkt_len = 8u + padded;
    size_t total = 8u + pkt_len + 4u;
    uint32_t sum = 0u;

    if (total > out_cap) {
        return 0u;
    }
    memset(out, 0, total);
    out[0] = 8u;
    out[1] = channel;
    asi_put_le16(out + 2u, (uint16_t)pkt_len);
    out[4] = seq;
    out[5] = iface;

    out[8] = sub_flags;
    asi_put_le16(out + 10u, sub_len);
    asi_put_le32(out + 12u, retcode);
    if (sub_len > 0u) {
        memcpy(out + 16u, payload, sub_len);
    }
    for (size_t i = 0u; i + 4u <= total - 4u; i += 4u) {
        sum += asi_get_le32(out + i);
    }
    asi_put_le32(out + total - 4u, 0xFFFFFFFFu - sum);
    return total;
}

static void test_real_dockchannel_streaming_rx_d9_query_and_zero_stall(void)
{
    /* 1. Verify GET_REPORT(0xD9) command packet format and LE32 checksum */
    uint8_t cmd_pkt[ASI_REAL_DCHID_CMD_PKT_SIZE];
    CHECK(asi_dchid_build_real_get_feature_packet(1u, 0xD9u, 0u, cmd_pkt) == ASI_OK);
    CHECK(cmd_pkt[0] == 8u && cmd_pkt[1] == ASI_REAL_DCHID_CH_CMD);
    CHECK(asi_get_le16(cmd_pkt + 2u) == 12u);
    CHECK(cmd_pkt[4] == 0u && cmd_pkt[5] == 1u);
    CHECK(cmd_pkt[8] == ASI_REAL_DCHID_FLAGS_GET_FEATURE);
    CHECK(asi_get_le16(cmd_pkt + 10u) == 1u && cmd_pkt[16] == 0xD9u);
    {
        uint32_t s = 0u;
        for (size_t i = 0u; i < sizeof(cmd_pkt); i += 4u) {
            s += asi_get_le32(cmd_pkt + i);
        }
        CHECK(s == 0xFFFFFFFFu);
    }
    CHECK(asi_dchid_build_real_get_feature_packet(16u, 0xD9u, 0u, cmd_pkt) == ASI_ERR_ARG);
    CHECK(asi_dchid_build_real_get_feature_packet(1u, 0xD9u, 0u, NULL) == ASI_ERR_ARG);

    /* 2. Build stream containing:
     *    - 5 bytes of stale/corrupt prefix garbage
     *    - 0xD9 ACK reply with factory J413 sensor dims (11500x7600, -5420..5420 x -180..7020)
     *    - Checksum-corrupted packet (must be rejected without flushing next packet!)
     *    - Valid 0x75 touch-move packet
     *    - Valid 0x75 touch-lift packet */
    uint8_t stream[1024];
    size_t slen = 0u;

    /* Garbage prefix */
    stream[slen++] = 0xAAu;
    stream[slen++] = 0xBBu;
    stream[slen++] = 0x08u; /* Fake hdr_len=8 with invalid channel 0x99 */
    stream[slen++] = 0x99u;
    stream[slen++] = 0xCCu;

    /* Real 0xD9 feature ACK reply */
    uint8_t d9_pay[17];
    d9_pay[0] = 0xD9u;
    asi_put_le32(d9_pay + 1u, 11500u);
    asi_put_le32(d9_pay + 5u,  7600u);
    asi_put_le16(d9_pay + 9u,  (uint16_t)(int16_t)-5420);
    asi_put_le16(d9_pay + 11u, (uint16_t)(int16_t)-180);
    asi_put_le16(d9_pay + 13u, (uint16_t)5420);
    asi_put_le16(d9_pay + 15u, (uint16_t)7020);
    slen += build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_CMD, 0u, 1u,
                                      ASI_REAL_DCHID_FLAGS_GET_FEATURE, 0u,
                                      d9_pay, (uint16_t)sizeof(d9_pay),
                                      stream + slen, sizeof(stream) - slen);

    /* Corrupted-checksum packet */
    uint8_t dummy[8] = { 0x02u, 0, 0, 0, 0, 0, 0, 0 };
    size_t bad_off = slen;
    size_t bad_len = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 1u, 1u, 0u, 0u,
                                               dummy, (uint16_t)sizeof(dummy),
                                               stream + slen, sizeof(stream) - slen);
    stream[bad_off + bad_len - 1u] ^= 0x55u; /* Flip checksum byte */
    slen += bad_len;

    /* Touch-move 0x75 + touch-lift 0x75 packets */
    uint8_t mtp_move[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];
    uint8_t mtp_lift[ASI_MTP75_HEADER_SIZE];
    mtp75_init_frame(mtp_move, sizeof(mtp_move), 1u, false);
    mtp75_set_finger(mtp_move, 0u, 4u, 2u, 100, 6200, 650);
    mtp75_init_frame(mtp_lift, sizeof(mtp_lift), 0u, false);

    slen += build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 2u, 1u, 0u, 0u,
                                      mtp_move, (uint16_t)sizeof(mtp_move),
                                      stream + slen, sizeof(stream) - slen);
    slen += build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 3u, 1u, 0u, 0u,
                                      mtp_lift, (uint16_t)sizeof(mtp_lift),
                                      stream + slen, sizeof(stream) - slen);

    /* Feed stream in tiny irregular non-blocking chunks (1, 3, 7, 2, 5 bytes...) */
    asi_real_dchid_rx_t rx;
    memset(&rx, 0, sizeof(rx));
    asi_real_dchid_rx_reset(&rx);

    static const size_t k_chunks[5] = { 1u, 3u, 7u, 2u, 5u };
    size_t pos = 0u;
    size_t step = 0u;
    bool got_d9 = false;
    bool got_move = false;
    bool got_lift = false;
    asi_trackpad_dims_t parsed_dims;
    memset(&parsed_dims, 0, sizeof(parsed_dims));

    while (pos < slen) {
        size_t clen = k_chunks[step++ % 5u];
        if (clen > slen - pos) {
            clen = slen - pos;
        }
        size_t off = 0u;
        while (off < clen) {
            size_t consumed = 0u;
            asi_real_dchid_pkt_t pkt;
            asi_status_t st = asi_real_dchid_rx_feed(&rx, stream + pos + off,
                                                     clen - off, &consumed, &pkt);
            CHECK(consumed > 0u);
            off += consumed;

            if (st == ASI_COMPLETE) {
                if (pkt.channel == ASI_REAL_DCHID_CH_CMD &&
                    pkt.iface == 1u &&
                    pkt.sub_flags == ASI_REAL_DCHID_FLAGS_GET_FEATURE &&
                    pkt.retcode == 0u) {
                    CHECK(asi_trackpad_dims_parse_d9(pkt.payload, pkt.sub_len, &parsed_dims) == ASI_OK);
                    got_d9 = true;
                } else if (pkt.channel == ASI_REAL_DCHID_CH_REPORT && pkt.iface == 1u) {
                    asi_mt_frame_t mt;
                    CHECK(asi_mt_decode_mtp75_frame(pkt.payload, pkt.sub_len, &mt) == ASI_OK);
                    if (mt.count == 1u && mt.contacts[0].y == 6200) {
                        got_move = true;
                    } else if (mt.count == 0u) {
                        got_lift = true;
                    }
                }
            }
        }
        pos += clen;
    }

    CHECK(rx.resync_count == 5u);
    CHECK(rx.checksum_errors == 1u);
    CHECK(got_d9 && got_move && got_lift);
    CHECK(parsed_dims.min_x == -5420 && parsed_dims.max_x == 5420);
    CHECK(parsed_dims.min_y == -180 && parsed_dims.max_y == 7020);
}

/* ==========================================================================
 * Test 25: Mac14,2 (J413) Caps Lock Green LED — Descriptor, Wire Packet,
 *          TX FIFO MMIO Sequence, TX-Full Fail-Safe & MTP CMD ACK
 * ========================================================================== */

typedef struct {
    uint64_t data_base;
    uint32_t tx_free;
    uint8_t  tx_bytes[128];
    size_t   tx_len;
    uint32_t tx32_writes;
    uint32_t bad_addr_accesses;
} sim_real_dc_tx_t;

static uint32_t sim_real_dc_mmio_rd32(void *ctx, uint64_t addr)
{
    sim_real_dc_tx_t *sim = (sim_real_dc_tx_t *)ctx;
    if (addr == sim->data_base + ASI_REAL_DC_DATA_TX_FREE) {
        return sim->tx_free;
    }
    sim->bad_addr_accesses++;
    return 0xFFFFFFFFu;
}

static void sim_real_dc_mmio_wr32(void *ctx, uint64_t addr, uint32_t val)
{
    sim_real_dc_tx_t *sim = (sim_real_dc_tx_t *)ctx;
    if (addr == sim->data_base + ASI_REAL_DC_DATA_TX32) {
        if (sim->tx_len + 4u <= sizeof(sim->tx_bytes)) {
            asi_put_le32(sim->tx_bytes + sim->tx_len, val);
            sim->tx_len += 4u;
        }
        if (sim->tx_free >= 4u && sim->tx_free != 0xFFFFFFFFu) {
            sim->tx_free -= 4u;
        }
        sim->tx32_writes++;
        return;
    }
    sim->bad_addr_accesses++;
}

static bool desc_contains_seq(const uint8_t *desc, size_t desc_len,
                              const uint8_t *seq, size_t seq_len)
{
    if (!desc || !seq || seq_len == 0u || seq_len > desc_len) {
        return false;
    }
    for (size_t i = 0u; i + seq_len <= desc_len; ++i) {
        if (memcmp(desc + i, seq, seq_len) == 0) {
            return true;
        }
    }
    return false;
}

static void test_caps_lock_led_descriptor_wire_tx_ack_and_failsafe(void)
{
    /* 1. Verify Keyboard HID Report Descriptors (standalone, MTP core, MTP combo)
     *    declare Report ID 0x01 + Usage Page (LEDs 0x08) Output Report (5 bits + 3 pad) */
    static const uint8_t k_kbd_id1_seq[] = {
        0x05u, 0x01u, 0x09u, 0x06u, 0xA1u, 0x01u, 0x85u, 0x01u
    };
    static const uint8_t k_led_out_seq[] = {
        0x95u, 0x05u, /* Report Count (5) */
        0x75u, 0x01u, /* Report Size (1) */
        0x05u, 0x08u, /* Usage Page (LEDs) */
        0x19u, 0x01u, /* Usage Minimum (Num Lock) */
        0x29u, 0x05u, /* Usage Maximum (Kana) */
        0x91u, 0x02u, /* Output (Data,Var,Abs) */
        0x95u, 0x01u, /* Report Count (1) */
        0x75u, 0x03u, /* Report Size (3) */
        0x91u, 0x01u  /* Output (Const) */
    };

    size_t kbd_len = 0u, mtp_core_len = 0u, mtp_combo_len = 0u;
    const uint8_t *kbd_desc       = asi_hid_kbd_get_descriptor(&kbd_len);
    const uint8_t *mtp_core_desc  = asi_hid_mtp_core_get_descriptor(&mtp_core_len);
    const uint8_t *mtp_combo_desc = asi_hid_mtp_combo_get_descriptor(&mtp_combo_len);

    CHECK(desc_contains_seq(kbd_desc, kbd_len, k_kbd_id1_seq, sizeof(k_kbd_id1_seq)));
    CHECK(desc_contains_seq(kbd_desc, kbd_len, k_led_out_seq, sizeof(k_led_out_seq)));
    CHECK(desc_contains_seq(mtp_core_desc, mtp_core_len, k_kbd_id1_seq, sizeof(k_kbd_id1_seq)));
    CHECK(desc_contains_seq(mtp_core_desc, mtp_core_len, k_led_out_seq, sizeof(k_led_out_seq)));
    CHECK(desc_contains_seq(mtp_combo_desc, mtp_combo_len, k_kbd_id1_seq, sizeof(k_kbd_id1_seq)));
    CHECK(desc_contains_seq(mtp_combo_desc, mtp_combo_len, k_led_out_seq, sizeof(k_led_out_seq)));

    /* 2. Verify Windows VHF LED Output Report parsing (Report ID 0x01, Caps Lock bit 0x02) */
    asi_kbd_state_t kbd;
    asi_kbd_state_init(&kbd);
    uint8_t leds = 0xFFu;

    const uint8_t rep_caps_on[2]  = { ASI_KBD_REPORT_ID, ASI_HID_LED_CAPS_LOCK };
    const uint8_t rep_caps_off[2] = { ASI_KBD_REPORT_ID, 0x00u };
    const uint8_t rep_zero_id[2]  = { 0x00u, ASI_HID_LED_NUM_LOCK | ASI_HID_LED_CAPS_LOCK };
    const uint8_t rep_1byte[1]    = { ASI_HID_LED_CAPS_LOCK | 0xE0u };
    const uint8_t rep_bad_id[2]   = { 0x05u, ASI_HID_LED_CAPS_LOCK };

    CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, rep_caps_on, 2u, &leds) == ASI_OK);
    CHECK(leds == ASI_HID_LED_CAPS_LOCK && kbd.led_state == ASI_HID_LED_CAPS_LOCK);

    CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, rep_caps_off, 2u, &leds) == ASI_OK);
    CHECK(leds == 0x00u && kbd.led_state == 0x00u);

    /* Zero-prefixed buffer with out-of-band reportId=0x01 (VHF edge case) */
    CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, rep_zero_id, 2u, &leds) == ASI_OK);
    CHECK(leds == (ASI_HID_LED_NUM_LOCK | ASI_HID_LED_CAPS_LOCK));
    CHECK((leds & ASI_HID_LED_CAPS_LOCK) == ASI_HID_LED_CAPS_LOCK);

    /* 1-byte stripped buffer masks padding bits [7:5] */
    CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, rep_1byte, 1u, &leds) == ASI_OK);
    CHECK(leds == ASI_HID_LED_CAPS_LOCK);

    /* Unrelated TLC Report ID (0x02 Mouse) rejected with ASI_ERR_PROTO, preserving kbd.led_state */
    CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, 0x02u, rep_caps_off, 2u, &leds) == ASI_ERR_PROTO);
    CHECK(kbd.led_state == ASI_HID_LED_CAPS_LOCK);

    /* Mismatched inline ID byte rejected with ASI_ERR_LENGTH */
    CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, rep_bad_id, 2u, &leds) == ASI_ERR_LENGTH);

    /* 3. Exact 24-byte DockChannel MTP wire packets (verified 1:1 against Asahi dockchannel-hid.c) */
    static const uint8_t k_expected_caps_on[ASI_REAL_DCHID_LED_PKT_SIZE] = {
        0x08u, 0x11u, 0x0Cu, 0x00u, /* hdr_len=8, ch=0x11 CMD, pkt_len=12 LE */
        0x00u, 0x02u, 0x00u, 0x00u, /* seq=0, iface=2 (kbd), pad=0 */
        0x40u, 0x00u, 0x02u, 0x00u, /* flags=0x40 (OUT|SET), unk=0, sub_len=2 LE */
        0x00u, 0x00u, 0x00u, 0x00u, /* retcode=0 */
        0x01u, 0x02u, 0x00u, 0x00u, /* Report ID=0x01, Caps Lock=0x02, 2B pad */
        0xB6u, 0xEAu, 0xF1u, 0xFFu  /* 0xFFFFFFFF - 0x000E1549 = 0xFFF1EAB6 LE */
    };
    static const uint8_t k_expected_caps_off[ASI_REAL_DCHID_LED_PKT_SIZE] = {
        0x08u, 0x11u, 0x0Cu, 0x00u, /* hdr_len=8, ch=0x11 CMD, pkt_len=12 LE */
        0x01u, 0x02u, 0x00u, 0x00u, /* seq=1, iface=2 (kbd), pad=0 */
        0x40u, 0x00u, 0x02u, 0x00u, /* flags=0x40 (OUT|SET), unk=0, sub_len=2 LE */
        0x00u, 0x00u, 0x00u, 0x00u, /* retcode=0 */
        0x01u, 0x00u, 0x00u, 0x00u, /* Report ID=0x01, Caps Lock=0x00, 2B pad */
        0xB5u, 0xECu, 0xF1u, 0xFFu  /* 0xFFFFFFFF - 0x000E134A = 0xFFF1ECB5 LE */
    };

    uint8_t pkt_on[ASI_REAL_DCHID_LED_PKT_SIZE];
    uint8_t pkt_off[ASI_REAL_DCHID_LED_PKT_SIZE];
    CHECK(asi_dchid_build_real_led_packet_ex(ASI_REAL_DCHID_IF_KBD, 0u,
                                             ASI_HID_LED_CAPS_LOCK, pkt_on) == ASI_OK);
    CHECK(memcmp(pkt_on, k_expected_caps_on, sizeof(pkt_on)) == 0);

    CHECK(asi_dchid_build_real_led_packet_ex(ASI_REAL_DCHID_IF_KBD, 1u,
                                             0x00u, pkt_off) == ASI_OK);
    CHECK(memcmp(pkt_off, k_expected_caps_off, sizeof(pkt_off)) == 0);

    /* Reject out-of-range interface & NULL buffer */
    CHECK(asi_dchid_build_real_led_packet_ex(ASI_REAL_DCHID_MAX_IFACES, 0u, 0x02u, pkt_on) == ASI_ERR_ARG);
    CHECK(asi_dchid_build_real_led_packet_ex(ASI_REAL_DCHID_IF_KBD, 0u, 0x02u, NULL) == ASI_ERR_ARG);

    /* Round-trip our TX packet through the real DockChannel streaming parser */
    {
        asi_real_dchid_rx_t rx;
        asi_real_dchid_pkt_t parsed;
        size_t consumed = 0u;
        memset(&rx, 0, sizeof(rx));
        asi_real_dchid_rx_reset(&rx);
        CHECK(asi_real_dchid_rx_feed(&rx, pkt_on, sizeof(pkt_on), &consumed, &parsed) == ASI_COMPLETE);
        CHECK(consumed == sizeof(pkt_on));
        CHECK(rx.checksum_errors == 0u && rx.resync_count == 0u);
        CHECK(parsed.channel == ASI_REAL_DCHID_CH_CMD);
        CHECK(parsed.seq == 0u && parsed.iface == ASI_REAL_DCHID_IF_KBD);
        CHECK(parsed.sub_flags == ASI_REAL_DCHID_FLAGS_SET_OUTPUT);
        CHECK(parsed.sub_len == 2u);
        CHECK(parsed.payload[0] == ASI_KBD_REPORT_ID && parsed.payload[1] == ASI_HID_LED_CAPS_LOCK);
    }

    /* 4. Real M2 DockChannel TX FIFO MMIO write sequence + TX-full fail-safe */
    sim_real_dc_tx_t sim;
    memset(&sim, 0, sizeof(sim));
    sim.data_base = 0x24EB34000ULL;
    sim.tx_free   = 64u;

    asi_mmio_ops_t mmio = {
        .read32  = sim_real_dc_mmio_rd32,
        .write32 = sim_real_dc_mmio_wr32,
        .read64  = NULL,
        .write64 = NULL,
        .ctx     = &sim
    };

    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_on, sizeof(pkt_on)) == ASI_OK);
    CHECK(sim.bad_addr_accesses == 0u);
    CHECK(sim.tx32_writes == 6u);
    CHECK(sim.tx_len == sizeof(pkt_on));
    CHECK(sim.tx_free == 40u);
    CHECK(memcmp(sim.tx_bytes, k_expected_caps_on, sizeof(k_expected_caps_on)) == 0);

    /* Second packet (Caps Lock OFF) succeeds cleanly when 40B free */
    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_off, sizeof(pkt_off)) == ASI_OK);
    CHECK(sim.tx32_writes == 12u);
    CHECK(sim.tx_len == 48u);
    CHECK(sim.tx_free == 16u);
    CHECK(memcmp(sim.tx_bytes + 24u, k_expected_caps_off, sizeof(k_expected_caps_off)) == 0);

    /* TX-full fail-safe: only 16B free (< 24B) -> ASI_ERR_FULL, 0 partial writes! */
    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_on, sizeof(pkt_on)) == ASI_ERR_FULL);
    CHECK(sim.tx32_writes == 12u && sim.tx_len == 48u);

    /* Boundary check: 23B free -> still ASI_ERR_FULL, 0 writes */
    sim.tx_free = 23u;
    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_on, sizeof(pkt_on)) == ASI_ERR_FULL);
    CHECK(sim.tx32_writes == 12u);

    /* Dead/unclocked MMIO (0xFFFFFFFF) -> ASI_ERR_FULL, 0 writes */
    sim.tx_free = 0xFFFFFFFFu;
    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_on, sizeof(pkt_on)) == ASI_ERR_FULL);
    CHECK(sim.tx32_writes == 12u);

    /* Invalid arguments (unaligned length, zero length, NULL) -> ASI_ERR_ARG */
    sim.tx_free = 64u;
    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_on, 22u) == ASI_ERR_ARG);
    CHECK(asi_real_dc_tx_write_packet(&mmio, sim.data_base, pkt_on, 0u) == ASI_ERR_ARG);
    CHECK(asi_real_dc_tx_write_packet(NULL, sim.data_base, pkt_on, sizeof(pkt_on)) == ASI_ERR_ARG);

    /* 5. MTP Keyboard LED CMD ACK recognition (retcode=0 OK & non-zero error) */
    {
        uint8_t ack_wire[64];
        uint8_t ack_pay[1] = { ASI_KBD_REPORT_ID };
        asi_real_dchid_rx_t rx;
        asi_real_dchid_pkt_t pkt;
        size_t consumed = 0u;
        size_t alen;

        memset(&rx, 0, sizeof(rx));
        asi_real_dchid_rx_reset(&rx);

        alen = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_CMD, 0u, ASI_REAL_DCHID_IF_KBD,
                                         ASI_REAL_DCHID_FLAGS_SET_OUTPUT, 0u,
                                         ack_pay, 1u, ack_wire, sizeof(ack_wire));
        CHECK(alen == 24u);
        CHECK(asi_real_dchid_rx_feed(&rx, ack_wire, alen, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(asi_dchid_is_real_led_ack(&pkt, ASI_REAL_DCHID_IF_KBD));
        CHECK(!asi_dchid_is_real_led_ack(&pkt, ASI_REAL_DCHID_IF_MT));
        CHECK(pkt.retcode == 0u && pkt.seq == 0u);

        /* Non-zero retcode ACK still identified as LED ACK so error counter increments */
        alen = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_CMD, 1u, ASI_REAL_DCHID_IF_KBD,
                                         ASI_REAL_DCHID_FLAGS_SET_OUTPUT, 0xE00002BCu,
                                         ack_pay, 1u, ack_wire, sizeof(ack_wire));
        CHECK(asi_real_dchid_rx_feed(&rx, ack_wire, alen, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(asi_dchid_is_real_led_ack(&pkt, ASI_REAL_DCHID_IF_KBD));
        CHECK(pkt.retcode == 0xE00002BCu && pkt.seq == 1u);

        /* Non-LED packets (GET_FEATURE 0xD9 ACK & normal keyboard input report) -> false */
        uint8_t d9_id[1] = { 0xD9u };
        alen = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_CMD, 0u, ASI_REAL_DCHID_IF_MT,
                                         ASI_REAL_DCHID_FLAGS_GET_FEATURE, 0u,
                                         d9_id, 1u, ack_wire, sizeof(ack_wire));
        CHECK(asi_real_dchid_rx_feed(&rx, ack_wire, alen, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(!asi_dchid_is_real_led_ack(&pkt, ASI_REAL_DCHID_IF_KBD));

        uint8_t kbd_in[10] = { ASI_KBD_REPORT_ID, 0, 0, ASI_HID_KEY_CAPS_LOCK, 0, 0, 0, 0, 0, 0 };
        alen = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 2u, ASI_REAL_DCHID_IF_KBD,
                                         0x00u, 0u, kbd_in, (uint16_t)sizeof(kbd_in),
                                         ack_wire, sizeof(ack_wire));
        CHECK(asi_real_dchid_rx_feed(&rx, ack_wire, alen, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(!asi_dchid_is_real_led_ack(&pkt, ASI_REAL_DCHID_IF_KBD));
    }

    /* 6. Zero-stub MTP=0 detection (TX_FREE==0 && RX_COUNT==0) & exponential LED retry backoff */
    CHECK(asi_real_dc_is_unready_stub(0u, 0u, 0u, 0u));
    CHECK(asi_real_dc_is_unready_stub(0xFFFFFFFFu, 0u, 0u, 0u));
    CHECK(asi_real_dc_is_unready_stub(0u, 0xFFFFFFFFu, 0u, 0u));
    CHECK(!asi_real_dc_is_unready_stub(64u, 0u, 0u, 0u));         /* Live TX FIFO ready */
    CHECK(!asi_real_dc_is_unready_stub(0u, 16u, 0u, 0u));         /* Live RX bytes pending */
    CHECK(!asi_real_dc_is_unready_stub(0u, 0u, 1u, 0u));          /* Prior RX packet observed */
    CHECK(!asi_real_dc_is_unready_stub(0u, 0u, 0u, 1u));          /* Prior LED TX succeeded */

    CHECK(asi_real_dc_led_retry_backoff_ms(1u, 100ULL, 5000ULL) == 100ULL);
    CHECK(asi_real_dc_led_retry_backoff_ms(2u, 100ULL, 5000ULL) == 200ULL);
    CHECK(asi_real_dc_led_retry_backoff_ms(3u, 100ULL, 5000ULL) == 400ULL);
    CHECK(asi_real_dc_led_retry_backoff_ms(4u, 100ULL, 5000ULL) == 800ULL);
    CHECK(asi_real_dc_led_retry_backoff_ms(6u, 100ULL, 5000ULL) == 3200ULL);
    CHECK(asi_real_dc_led_retry_backoff_ms(7u, 100ULL, 5000ULL) == 5000ULL);
    CHECK(asi_real_dc_led_retry_backoff_ms(50u, 100ULL, 5000ULL) == 5000ULL);
}

/* ==========================================================================
 * Test 26: Block 2 UX — FnMode=1 (Mac Media-First) & FnMode=0 (Standard)
 *          F1..F12 Hotkeys (Brightness, Win+Tab, Win+S, BLKB, Media/Volume)
 *          + Per-Key Release-Order Latching Safety
 * ========================================================================== */

static void test_block2_fn_mode_mac_media_and_standard_hotkeys(void)
{
    asi_kbd_state_t kbd;
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];
    uint8_t gp[ASI_KBD_HID_REPORT_SIZE];
    uint8_t gr[ASI_KBD_HID_REPORT_SIZE];
    const uint8_t empty[10] = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x00u };

    /* 1. Default init is FnMode=1 (Mac media-first) + GlobeLayoutSwitch=1 */
    asi_kbd_state_init(&kbd);
    CHECK(kbd.fn_media_default);
    CHECK(kbd.globe_layout_switch);
    CHECK(asi_kbd_get_fn_mode(&kbd) == ASI_FN_MODE_MAC_MEDIA);

    /* 2. FnMode=1: Bare F1/F2 -> Display Brightness -/+ (Consumer 0x70 / 0x6F) */
    {
        const uint8_t f1[10] = { 0x01u, 0, 0, ASI_HID_KEY_F1, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t f2[10] = { 0x01u, 0, 0, ASI_HID_KEY_F2, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, f1, sizeof(f1), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
        CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(crep[0] == ASI_CONSUMER_REPORT_ID && crep[1] == 0u &&
              crep[2] == ASI_CONSUMER_B2_BRIGHT_DOWN);

        CHECK(asi_hid_kbd_translate(&kbd, f2, sizeof(f2), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
        CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(crep[1] == 0u && crep[2] == ASI_CONSUMER_B2_BRIGHT_UP);

        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(crep[1] == 0u && crep[2] == 0u);
    }

    /* 3. FnMode=1: Bare F3 -> Win+Tab (Task View / Mission Control),
     *              Bare F4 -> Win+S   (Windows Search / Spotlight) */
    {
        const uint8_t f3[10] = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t f4[10] = { 0x01u, 0, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };

        CHECK(asi_hid_kbd_translate(&kbd, f3, sizeof(f3), krep) == ASI_OK);
        CHECK(krep[0] == ASI_KBD_REPORT_ID);
        CHECK(krep[1] == ASI_HID_MOD_LGUI);
        CHECK(krep[3] == ASI_HID_KEY_TAB);
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));

        /* Release F3 cleanly clears both Left GUI and Tab */
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);

        CHECK(asi_hid_kbd_translate(&kbd, f4, sizeof(f4), krep) == ASI_OK);
        CHECK(krep[0] == ASI_KBD_REPORT_ID);
        CHECK(krep[1] == ASI_HID_MOD_LGUI);
        CHECK(krep[3] == ASI_HID_KEY_S);
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));

        /* Release F4 cleanly clears both Left GUI and S */
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
    }

    /* 4. FnMode=1: Bare F5/F6 -> Keyboard Backlight -/+ (rising edge, suppressed key) */
    {
        const uint8_t f5[10] = { 0x01u, 0, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t f6[10] = { 0x01u, 0, 0, ASI_HID_KEY_F6, 0, 0, 0, 0, 0, 0x00u };

        CHECK(asi_hid_kbd_translate(&kbd, f5, sizeof(f5), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_NONE);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_DOWN);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        /* Holding F5 does not re-step */
        CHECK(asi_hid_kbd_translate(&kbd, f5, sizeof(f5), krep) == ASI_OK);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        CHECK(asi_hid_kbd_translate(&kbd, f6, sizeof(f6), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_NONE);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_UP);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 5. FnMode=1: Bare F7..F12 -> Media Prev/Play/Next + Mute/Vol-/Vol+ */
    {
        const uint8_t f7_12[10] = {
            0x01u, 0, 0,
            ASI_HID_KEY_F7, ASI_HID_KEY_F8, ASI_HID_KEY_F9,
            ASI_HID_KEY_F10, ASI_HID_KEY_F11, ASI_HID_KEY_F12,
            0x00u
        };
        CHECK(asi_hid_kbd_translate(&kbd, f7_12, sizeof(f7_12), krep) == ASI_OK);
        for (size_t i = 0u; i < ASI_KBD_MAX_KEYS; ++i) {
            CHECK(krep[3u + i] == ASI_HID_KEY_NONE);
        }
        CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(crep[1] == (ASI_CONSUMER_B1_PREV_TRACK | ASI_CONSUMER_B1_PLAY_PAUSE |
                          ASI_CONSUMER_B1_NEXT_TRACK | ASI_CONSUMER_B1_MUTE |
                          ASI_CONSUMER_B1_VOL_DOWN | ASI_CONSUMER_B1_VOL_UP));
        CHECK(crep[2] == 0u);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(crep[1] == 0u && crep[2] == 0u);
    }

    /* 6. FnMode=1: Fn+F1..F12 -> Standard F1..F12 (no Consumer, no LGUI, no BLKB) */
    {
        const uint8_t fn_f1_6[10] = {
            0x01u, 0, 0,
            ASI_HID_KEY_F1, ASI_HID_KEY_F2, ASI_HID_KEY_F3,
            ASI_HID_KEY_F4, ASI_HID_KEY_F5, ASI_HID_KEY_F6,
            0x01u
        };
        const uint8_t fn_f7_12[10] = {
            0x01u, 0, 0,
            ASI_HID_KEY_F7, ASI_HID_KEY_F8, ASI_HID_KEY_F9,
            ASI_HID_KEY_F10, ASI_HID_KEY_F11, ASI_HID_KEY_F12,
            0x01u
        };
        CHECK(asi_hid_kbd_translate(&kbd, fn_f1_6, sizeof(fn_f1_6), krep) == ASI_OK);
        CHECK(krep[1] == 0u);
        CHECK(krep[3] == ASI_HID_KEY_F1 && krep[4] == ASI_HID_KEY_F2 &&
              krep[5] == ASI_HID_KEY_F3 && krep[6] == ASI_HID_KEY_F4 &&
              krep[7] == ASI_HID_KEY_F5 && krep[8] == ASI_HID_KEY_F6);
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);

        CHECK(asi_hid_kbd_translate(&kbd, fn_f7_12, sizeof(fn_f7_12), krep) == ASI_OK);
        CHECK(krep[1] == 0u);
        CHECK(krep[3] == ASI_HID_KEY_F7 && krep[4] == ASI_HID_KEY_F8 &&
              krep[5] == ASI_HID_KEY_F9 && krep[6] == ASI_HID_KEY_F10 &&
              krep[7] == ASI_HID_KEY_F11 && krep[8] == ASI_HID_KEY_F12);
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));

        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, gp, gr));
    }

    /* 7. FnMode=1: Navigation keys still require Fn (FnMode only inverts F1..F12) */
    {
        const uint8_t bare_bs[10] = { 0x01u, 0, 0, ASI_HID_KEY_BACKSPACE, ASI_HID_KEY_LEFT, 0, 0, 0, 0, 0x00u };
        const uint8_t fn_bs[10]   = { 0x01u, 0, 0, ASI_HID_KEY_BACKSPACE, ASI_HID_KEY_LEFT, 0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&kbd, bare_bs, sizeof(bare_bs), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_BACKSPACE && krep[4] == ASI_HID_KEY_LEFT);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        CHECK(asi_hid_kbd_translate(&kbd, fn_bs, sizeof(fn_bs), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_DELETE && krep[4] == ASI_HID_KEY_HOME);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 8. FnMode=1 release-order & mid-hold latching:
     *    - Press Fn+F4 (standard F4), release Fn first -> stays F4 (NO spurious Win+S!)
     *    - Press bare F3 (Win+Tab), press Fn mid-hold -> stays Win+Tab (NO flip to F3!)
     *    - Rollover while F4 (Win+S) held preserves synthetic LGUI + S cleanly */
    {
        const uint8_t fn_f4[10]   = { 0x01u, 0, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x01u };
        const uint8_t f4_nofn[10] = { 0x01u, 0, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_f4, sizeof(fn_f4), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_F4);
        CHECK(asi_hid_kbd_translate(&kbd, f4_nofn, sizeof(f4_nofn), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_F4);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);

        const uint8_t f3_nofn[10] = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t f3_fn[10]   = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&kbd, f3_nofn, sizeof(f3_nofn), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
        CHECK(asi_hid_kbd_translate(&kbd, f3_fn, sizeof(f3_fn), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);

        /* Phantom rollover while Win+S is held preserves LGUI + S and releases cleanly */
        const uint8_t f4_down[10] = { 0x01u, 0, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t ov[10]      = { 0x01u, 0, 0, ASI_HID_KEY_ERR_ROLLOVER, 1, 1, 1, 1, 1, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, f4_down, sizeof(f4_down), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_S);
        CHECK(asi_hid_kbd_translate(&kbd, ov, sizeof(ov), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_S);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
    }

    /* 9. FnMode=0 (Standard): Bare F3/F4 = standard F3/F4; Fn+F3 = Win+Tab, Fn+F4 = Win+S
     *    + releasing Fn before F3 keeps Win+Tab latched and releases LGUI cleanly */
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    CHECK(asi_kbd_get_fn_mode(&kbd) == ASI_FN_MODE_STANDARD);
    {
        const uint8_t bare_f34[10] = { 0x01u, 0, 0, ASI_HID_KEY_F3, ASI_HID_KEY_F4, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, bare_f34, sizeof(bare_f34), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_F3 && krep[4] == ASI_HID_KEY_F4);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        const uint8_t fn_f3[10] = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x01u };
        const uint8_t f3_up[10] = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_f3, sizeof(fn_f3), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
        /* Release Fn first while F3 still held -> stays Win+Tab, no spurious F3 */
        CHECK(asi_hid_kbd_translate(&kbd, f3_up, sizeof(f3_up), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
        /* Release F3 -> both LGUI and Tab release cleanly */
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);

        const uint8_t fn_f4[10] = { 0x01u, 0, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_f4, sizeof(fn_f4), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_S);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, gp, gr));
    }
}

/* ==========================================================================
 * Test 27: Block 2 UX — Fn+Esc Live Fn-Lock Toggle, Esc Swallowing,
 *          Edge Detection & Mid-Hold Invariance
 * ========================================================================== */

static void test_block2_fn_esc_live_toggle_and_persistence_contract(void)
{
    asi_kbd_state_t kbd;
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t gp[ASI_KBD_HID_REPORT_SIZE];
    uint8_t gr[ASI_KBD_HID_REPORT_SIZE];
    bool new_media = true;

    const uint8_t empty[10]     = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t fn_only[10]   = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x01u };
    const uint8_t bare_esc[10]  = { 0x01u, 0, 0, ASI_HID_KEY_ESC, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t fn_esc[10]    = { 0x01u, 0, 0, ASI_HID_KEY_ESC, 0, 0, 0, 0, 0, 0x01u };
    const uint8_t bare_f3[10]   = { 0x01u, 0, 0, ASI_HID_KEY_F3,  0, 0, 0, 0, 0, 0x00u };
    const uint8_t bare_f4[10]   = { 0x01u, 0, 0, ASI_HID_KEY_F4,  0, 0, 0, 0, 0, 0x00u };

    asi_kbd_state_init(&kbd);
    CHECK(kbd.fn_media_default);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));

    /* 1. Bare Esc passes through normally and never flips FnMode */
    CHECK(asi_hid_kbd_translate(&kbd, bare_esc, sizeof(bare_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_ESC);
    CHECK(kbd.fn_media_default);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    /* 2. Pressing Esc FIRST then Fn -> Esc stays plain Esc, NO Fn-Lock toggle */
    CHECK(asi_hid_kbd_translate(&kbd, bare_esc, sizeof(bare_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_ESC);
    CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_ESC);
    CHECK(kbd.fn_media_default);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, gp, gr));

    /* 3. Fn+Esc rising edge flips FnMode 1 -> 0, swallows Esc, notifies once */
    CHECK(asi_hid_kbd_translate(&kbd, fn_only, sizeof(fn_only), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
    CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
    CHECK(!kbd.fn_media_default);
    CHECK(asi_kbd_get_fn_mode(&kbd) == ASI_FN_MODE_STANDARD);
    CHECK(asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));
    CHECK(!new_media);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));

    /* Holding Fn+Esc across repeated reports does NOT double-toggle */
    CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE && !kbd.fn_media_default);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));

    /* Releasing Fn FIRST while Esc is still held keeps Esc swallowed & no re-toggle */
    CHECK(asi_hid_kbd_translate(&kbd, bare_esc, sizeof(bare_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE && !kbd.fn_media_default);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media));
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, gp, gr));

    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, gp, gr));

    /* Bare F3 now sends standard F3 (FnMode=0 active) */
    CHECK(asi_hid_kbd_translate(&kbd, bare_f3, sizeof(bare_f3), krep) == ASI_OK);
    CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_F3);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    /* 4. Hold Fn and tap Esc twice -> flips 0 -> 1 -> 0 cleanly, no Globe tap on release */
    CHECK(asi_hid_kbd_translate(&kbd, fn_only, sizeof(fn_only), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE && kbd.fn_media_default);
    CHECK(asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media) && new_media);

    CHECK(asi_hid_kbd_translate(&kbd, fn_only, sizeof(fn_only), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
    CHECK(krep[3] == ASI_HID_KEY_NONE && !kbd.fn_media_default);
    CHECK(asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media) && !new_media);

    CHECK(asi_hid_kbd_translate(&kbd, fn_only, sizeof(fn_only), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, gp, gr));

    /* Toggle back to FnMode=1 */
    CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
    CHECK(kbd.fn_media_default && asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media) && new_media);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    /* Bare F4 now sends Win+S again */
    CHECK(asi_hid_kbd_translate(&kbd, bare_f4, sizeof(bare_f4), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_S);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    /* 5. Mid-hold invariance: hold bare F3 (Win+Tab in FnMode=1), press Fn+Esc to flip
     *    to FnMode=0 while F3 stays held -> F3 stays Win+Tab until released cleanly */
    {
        const uint8_t f3_plus_fn_esc[10] = {
            0x01u, 0, 0, ASI_HID_KEY_F3, ASI_HID_KEY_ESC, 0, 0, 0, 0, 0x01u
        };
        CHECK(asi_hid_kbd_translate(&kbd, bare_f3, sizeof(bare_f3), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
        CHECK(asi_hid_kbd_translate(&kbd, f3_plus_fn_esc, sizeof(f3_plus_fn_esc), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB && krep[4] == ASI_HID_KEY_NONE);
        CHECK(!kbd.fn_media_default);
        CHECK(asi_hid_kbd_take_fn_mode_changed(&kbd, &new_media) && !new_media);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_NONE);
    }
}

/* ==========================================================================
 * Test 28: Block 2 UX — Standalone Globe/Fn Tap -> Win+Space, Chorded
 *          Suppression (Keys, Mods, Consumer, Trackpad) & Caps Lock LED Regression
 * ========================================================================== */

static void test_block2_globe_standalone_tap_chord_suppression_and_caps_led_regression(void)
{
    asi_kbd_state_t kbd;
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];
    uint8_t press[ASI_KBD_HID_REPORT_SIZE];
    uint8_t release[ASI_KBD_HID_REPORT_SIZE];

    const uint8_t empty[10]   = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t fn_b0[10]   = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x01u };
    const uint8_t fn_b1[10]   = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x02u };
    const uint8_t expected_press[ASI_KBD_HID_REPORT_SIZE] = {
        ASI_KBD_REPORT_ID, ASI_HID_MOD_LGUI, 0x00u, ASI_HID_KEY_SPACE, 0, 0, 0, 0, 0
    };
    const uint8_t expected_release[ASI_KBD_HID_REPORT_SIZE] = {
        ASI_KBD_REPORT_ID, 0x00u, 0x00u, 0x00u, 0, 0, 0, 0, 0
    };

    asi_kbd_state_init(&kbd);

    /* 1. Standalone Globe/Fn tap (bit 0 = 0x01) -> clean Win+Space press + release */
    CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
    /* Duplicate keepalive report while Globe held does not clear or fire early */
    CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
    /* Clean release synthesizes Win+Space tap */
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(asi_hid_kbd_take_globe_tap(&kbd, press, release));
    CHECK(memcmp(press, expected_press, sizeof(expected_press)) == 0);
    CHECK(memcmp(release, expected_release, sizeof(expected_release)) == 0);
    /* Consumed once */
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));

    /* 2. Standalone Globe/Fn tap with bit 1 = 0x02 also triggers Win+Space */
    CHECK(asi_hid_kbd_translate(&kbd, fn_b1, sizeof(fn_b1), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(asi_hid_kbd_take_globe_tap(&kbd, press, release));
    CHECK(memcmp(press, expected_press, sizeof(expected_press)) == 0);
    CHECK(memcmp(release, expected_release, sizeof(expected_release)) == 0);

    /* 3. Globe chorded with regular key (Fn + A -> release A -> release Fn): NO Win+Space */
    {
        const uint8_t fn_a[10] = { 0x01u, 0, 0, ASI_HID_KEY_A, 0, 0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_a, sizeof(fn_a), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_A);
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
    }

    /* 4. Globe chorded with modifier (Fn + LShift -> release LShift -> release Fn): NO Win+Space */
    {
        const uint8_t fn_sh[10] = { 0x01u, ASI_HID_MOD_LSHIFT, 0, 0, 0, 0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_sh, sizeof(fn_sh), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
    }

    /* 5. Key held BEFORE Fn pressed (A down -> Fn down -> A up -> Fn up): NO Win+Space */
    {
        const uint8_t key_a[10] = { 0x01u, 0, 0, ASI_HID_KEY_A, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t fn_a[10]  = { 0x01u, 0, 0, ASI_HID_KEY_A, 0, 0, 0, 0, 0, 0x01u };
        CHECK(asi_hid_kbd_translate(&kbd, key_a, sizeof(key_a), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_a, sizeof(fn_a), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
    }

    /* 6. Trackpad click/gesture while Globe held cancels standalone Globe tap */
    CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
    asi_hid_kbd_notify_external_activity(&kbd);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));

    /* External activity while Globe NOT held must NOT taint the next standalone tap */
    asi_hid_kbd_notify_external_activity(&kbd);
    CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(asi_hid_kbd_take_globe_tap(&kbd, press, release));

    /* 7. Hardware 0x52 consumer report while Globe held cancels standalone Globe tap */
    {
        const uint8_t hw52_on[2]  = { ASI_CONSUMER_REPORT_ID, ASI_CONSUMER_B1_PLAY_PAUSE };
        const uint8_t hw52_off[2] = { ASI_CONSUMER_REPORT_ID, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_update_hw_consumer(&kbd, hw52_on, sizeof(hw52_on), crep));
        CHECK(asi_hid_kbd_update_hw_consumer(&kbd, hw52_off, sizeof(hw52_off), crep));
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
    }

    /* 8. Simultaneous Fn release + key press in same report suppresses Globe tap */
    {
        const uint8_t key_a[10] = { 0x01u, 0, 0, ASI_HID_KEY_A, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, key_a, sizeof(key_a), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_A);
        CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 9. GlobeLayoutSwitch = 0 disables standalone Globe -> Win+Space cleanly */
    asi_kbd_set_globe_layout_switch(&kbd, false);
    CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, release));

    asi_kbd_set_globe_layout_switch(&kbd, true);
    CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    CHECK(asi_hid_kbd_take_globe_tap(&kbd, press, release));

    /* 10. Caps Lock Green LED (1.0.0.11) regression alongside Block 2 UX */
    {
        const uint8_t led_on[2]  = { ASI_KBD_REPORT_ID, ASI_HID_LED_CAPS_LOCK };
        const uint8_t led_off[2] = { ASI_KBD_REPORT_ID, 0x00u };
        const uint8_t bare_f3[10] = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t fn_esc[10]  = { 0x01u, 0, 0, ASI_HID_KEY_ESC, 0, 0, 0, 0, 0, 0x01u };
        uint8_t leds = 0u;
        uint8_t led_pkt[ASI_REAL_DCHID_LED_PKT_SIZE];

        CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, led_on, sizeof(led_on), &leds) == ASI_OK);
        CHECK(leds == ASI_HID_LED_CAPS_LOCK && kbd.led_state == ASI_HID_LED_CAPS_LOCK);
        CHECK(asi_dchid_build_real_led_packet_ex(ASI_REAL_DCHID_IF_KBD, 0u, leds, led_pkt) == ASI_OK);
        CHECK(led_pkt[16] == ASI_KBD_REPORT_ID && led_pkt[17] == ASI_HID_LED_CAPS_LOCK);

        /* Run F3->Win+Tab, Fn+Esc toggle, and Globe tap -> LED state remains intact */
        CHECK(asi_hid_kbd_translate(&kbd, bare_f3, sizeof(bare_f3), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_esc, sizeof(fn_esc), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, fn_b0, sizeof(fn_b0), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(asi_hid_kbd_take_globe_tap(&kbd, press, release));
        CHECK(kbd.led_state == ASI_HID_LED_CAPS_LOCK);

        /* Caps Lock OFF preserves FnMode and GlobeLayoutSwitch */
        bool saved_fn = kbd.fn_media_default;
        bool saved_gl = kbd.globe_layout_switch;
        CHECK(asi_hid_kbd_parse_leds_with_id(&kbd, ASI_KBD_REPORT_ID, led_off, sizeof(led_off), &leds) == ASI_OK);
        CHECK(leds == 0x00u && kbd.led_state == 0x00u);
        CHECK(kbd.fn_media_default == saved_fn && kbd.globe_layout_switch == saved_gl);
    }

    /* Null safety checks on new API helpers */
    CHECK(asi_kbd_get_fn_mode(NULL) == ASI_FN_MODE_DEFAULT);
    CHECK(!asi_hid_kbd_take_fn_mode_changed(NULL, NULL));
    CHECK(!asi_hid_kbd_take_globe_tap(NULL, press, release));
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, NULL, release));
    CHECK(!asi_hid_kbd_take_globe_tap(&kbd, press, NULL));
    asi_kbd_set_fn_mode(NULL, ASI_FN_MODE_STANDARD);
    asi_kbd_set_globe_layout_switch(NULL, false);
    asi_hid_kbd_notify_external_activity(NULL);
}

typedef struct {
    uint64_t asc_base;
    uint64_t mbox_offset;
    uint32_t cpu_ctrl;
    uint64_t a2i_msg0;
    uint8_t  a2i_ep;
    uint32_t a2i_count;
} sim_param_asc_t;

static uint32_t sim_param_asc_rd32(void *ctx, uint64_t addr)
{
    sim_param_asc_t *s = (sim_param_asc_t *)ctx;
    uint64_t mbox = s->asc_base + s->mbox_offset;
    if (addr == s->asc_base + ASI_ASC_CPU_CONTROL) {
        return s->cpu_ctrl;
    }
    if (addr == mbox + ASI_ASC_MBOX_A2I_CONTROL) {
        return (s->a2i_count == 0u) ? ASI_ASC_MBOX_CTRL_EMPTY : 0u;
    }
    if (addr == mbox + ASI_ASC_MBOX_I2A_CONTROL) {
        return ASI_ASC_MBOX_CTRL_EMPTY;
    }
    return 0u;
}

static void sim_param_asc_wr32(void *ctx, uint64_t addr, uint32_t val)
{
    sim_param_asc_t *s = (sim_param_asc_t *)ctx;
    if (addr == s->asc_base + ASI_ASC_CPU_CONTROL) {
        s->cpu_ctrl = val;
    }
}

static uint64_t sim_param_asc_rd64(void *ctx, uint64_t addr)
{
    (void)ctx;
    (void)addr;
    return 0ULL;
}

static void sim_param_asc_wr64(void *ctx, uint64_t addr, uint64_t val)
{
    sim_param_asc_t *s = (sim_param_asc_t *)ctx;
    uint64_t mbox = s->asc_base + s->mbox_offset;
    if (addr == mbox + ASI_ASC_MBOX_A2I_SEND0) {
        s->a2i_msg0 = val;
    } else if (addr == mbox + ASI_ASC_MBOX_A2I_SEND1) {
        s->a2i_ep = (uint8_t)(val & 0xFFu);
        s->a2i_count++;
    }
}

static void test_m4_soc_board_profiles_bars_and_offsets(void)
{
    size_t count = 0u;
    const asi_input_board_profile_t *tbl = asi_input_get_board_table(&count);
    CHECK(tbl != NULL && count == 9u);

    /* 1. T6041 (Mac16,5 / J616c) aligned to live IODT reg[1..3] (no off-by-one!) */
    const asi_input_board_profile_t *p616c = asi_input_find_board_by_id("J616cAP");
    CHECK(p616c != NULL);
    CHECK(p616c->soc_id == ASI_INPUT_SOC_T6041);
    CHECK(p616c->dc_irq_base  == 0x514B14000ULL);
    CHECK(p616c->dc_cfg_base  == 0x514B30000ULL);
    CHECK(p616c->dc_data_base == 0x514B34000ULL);
    CHECK(p616c->asc_base     == 0x514600000ULL);
    CHECK(p616c->asc_mbox_offset == 0x8000ULL);
    CHECK(p616c->tp_width_hmm == 15600u && p616c->tp_height_hmm == 9600u);

    /* T6041 14" (J614c / Mac16,6) */
    const asi_input_board_profile_t *p614c =
        asi_input_resolve_board_profile(NULL, "Mac16,6", NULL, 0u, 0u, 0ULL);
    CHECK(p614c != NULL && p614c->soc_id == ASI_INPUT_SOC_T6041);
    CHECK(strcmp(p614c->board_id, "j614c") == 0);
    CHECK(p614c->tp_width_hmm == 13500u && p614c->tp_height_hmm == 8200u);

    /* 2. T6040 (M4 Pro J614s / J616s) */
    const asi_input_board_profile_t *p614s =
        asi_input_resolve_board_profile("J614s", NULL, NULL, 0u, 0u, 0ULL);
    const asi_input_board_profile_t *p616s =
        asi_input_resolve_board_profile("J616", "Mac16,7", "T6040", 0u, 0u, 0ULL);
    CHECK(p614s != NULL && p614s->soc_id == ASI_INPUT_SOC_T6040);
    CHECK(p614s->dc_irq_base == 0x514B14000ULL && p614s->asc_mbox_offset == 0x8000ULL);
    CHECK(p614s->tp_width_hmm == 13500u && p614s->tp_height_hmm == 8200u);
    CHECK(p616s != NULL && p616s->soc_id == ASI_INPUT_SOC_T6040);
    CHECK(strcmp(p616s->board_id, "j616s") == 0);
    CHECK(p616s->tp_width_hmm == 15600u && p616s->tp_height_hmm == 9600u);

    /* 3. T8132 (M4 Air J613/J713, J615/J715, M4 MBP 14" J604) — MMIO > 0x300000000 must NOT misclassify as 16" Mac16,5! */
    const asi_input_board_profile_t *p613 =
        asi_input_resolve_board_profile("J613", "Mac16,12", "T8132", 0x52u, 10u, 0x39EB14000ULL);
    const asi_input_board_profile_t *p713 = asi_input_find_board_by_id("J713AP");
    const asi_input_board_profile_t *p615 =
        asi_input_resolve_board_profile("J615", "Mac16,13", "T8132", 0x52u, 10u, 0x39EB14000ULL);
    const asi_input_board_profile_t *p604 =
        asi_input_resolve_board_profile(NULL, "Mac16,1", NULL, 0u, 0u, 0x39EB14000ULL);
    CHECK(p613 != NULL && p613 == p713 && p613->soc_id == ASI_INPUT_SOC_T8132);
    CHECK(p613->asc_mbox_offset == 0x8000ULL);
    CHECK(p613->dc_irq_base == ASI_T8132_DC_MTP_IRQ_BASE && p613->asc_base == ASI_T8132_MTP_ASC_BASE);
    CHECK(p613->tp_width_hmm == 11500u && p613->tp_height_hmm == 7600u);
    CHECK(p613->tp_min_x == -6400 && p613->tp_max_x == 6400 &&
          p613->tp_min_y == -200 && p613->tp_max_y == 7500);
    CHECK(p615 != NULL && p615->soc_id == ASI_INPUT_SOC_T8132);
    CHECK(p615->dc_data_base == ASI_T8132_DC_MTP_DATA_BASE);
    CHECK(asi_input_resolve_board_profile(NULL, NULL, NULL, 0u, 0u, ASI_T8132_DC_MTP_IRQ_BASE)->soc_id == ASI_INPUT_SOC_T8132);
    CHECK(p615->tp_width_hmm == 13500u && p615->tp_height_hmm == 8400u);
    CHECK(p615->tp_min_x == -6800 && p615->tp_max_x == 6800 &&
          p615->tp_min_y == -200 && p615->tp_max_y == 8100);
    CHECK(p604 != NULL && p604->soc_id == ASI_INPUT_SOC_T8132);
    CHECK(strcmp(p604->board_id, "j604") == 0);
    CHECK(p604->tp_width_hmm == 13500u && p604->tp_height_hmm == 8200u);

    /* 4. T8112 (M2 Air J413 / J415) */
    const asi_input_board_profile_t *p413 =
        asi_input_resolve_board_profile(NULL, NULL, NULL, 0u, 0u, 0x24EB14000ULL);
    const asi_input_board_profile_t *p415 =
        asi_input_resolve_board_profile("J415AP", NULL, NULL, 0u, 0u, 0x24EB14000ULL);
    CHECK(p413 != NULL && p413->soc_id == ASI_INPUT_SOC_T8112);
    CHECK(p413->dc_irq_base == 0x24EB14000ULL && p413->dc_data_base == 0x24EB34000ULL);
    CHECK(p413->tp_width_hmm == 11500u && p413->tp_height_hmm == 7600u);
    CHECK(p413->tp_min_x == -6400 && p413->tp_max_x == 6400 &&
          p413->tp_min_y == -200 && p413->tp_max_y == 7500);
    CHECK(p415 != NULL && p415->soc_id == ASI_INPUT_SOC_T8112);
    CHECK(p415->tp_width_hmm == 13500u && p415->tp_height_hmm == 8400u);
    CHECK(p415->tp_min_x == -6800 && p415->tp_max_x == 6800 &&
          p415->tp_min_y == -200 && p415->tp_max_y == 8100);

    /* 5. Trackpad dims & PTP descriptor generation from profile */
    asi_trackpad_dims_t dims;
    asi_trackpad_axes_t axes;
    asi_trackpad_dims_from_profile(p604, &dims);
    CHECK(dims.valid && dims.width_hundredths_mm == 13500u && dims.height_hundredths_mm == 8200u);
    CHECK(asi_trackpad_axes_from_dims(&dims, &axes) == ASI_OK);
    CHECK(axes.x.logical_min == -6300 && axes.x.logical_max == 6300);

    /* 6. Parameterized asc_mbox_offset (non-default offset e.g. 0xC000 vs default 0x8000) */
    sim_param_asc_t sim_asc;
    memset(&sim_asc, 0, sizeof(sim_asc));
    sim_asc.asc_base    = 0x39E600000ULL;
    sim_asc.mbox_offset = 0xC000ULL;
    asi_mmio_ops_t asc_mmio = {
        .read32  = sim_param_asc_rd32,
        .write32 = sim_param_asc_wr32,
        .read64  = sim_param_asc_rd64,
        .write64 = sim_param_asc_wr64,
        .ctx     = &sim_asc
    };
    asi_dockchannel_cfg_t cfg;
    asi_dockchannel_cfg_from_profile(&cfg, p613, &asc_mmio);
    CHECK(cfg.asc_mbox_offset == 0x8000ULL);
    cfg.irq_base        = 0x39EB14000ULL;
    cfg.cfg_base        = 0x39EB30000ULL;
    cfg.data_base       = 0x39EB34000ULL;
    cfg.asc_base        = sim_asc.asc_base;
    cfg.asc_mbox_offset = sim_asc.mbox_offset;

    asi_dockchannel_mtp_t dc;
    asi_transport_t tr;
    CHECK(asi_dockchannel_mtp_transport_bind(&dc, &cfg, &tr) == ASI_OK);
    CHECK(asi_rtkit_mtp_start(&dc) == ASI_OK);
    CHECK((sim_asc.cpu_ctrl & ASI_ASC_CPU_CONTROL_START) != 0u);
    CHECK(sim_asc.a2i_count == 1u);
    CHECK(sim_asc.a2i_ep == ASI_RTKIT_EP_MGMT);
}

/* ==========================================================================
 * Test 30: Force Touch / Taptic Engine Actuator (M8a)
 * ========================================================================== */

static void test_actuator_haptic_mtp_tx_features_and_pressure(void)
{
    size_t desc_len = 0u;
    const uint8_t *desc = asi_hid_actuator_get_descriptor(&desc_len);
    CHECK(desc != NULL && desc_len >= 40u);
    CHECK(desc[0] == 0x05u && desc[1] == 0x0Eu); /* Usage Page (Haptics) */

    asi_actuator_state_t st;
    asi_actuator_init(&st);
    CHECK(st.enabled && !st.auto_feedback && st.gain_pct == 100u);

    /* Feature Get/Set (Report ID 0x54, 6 bytes) */
    uint8_t fbuf[ASI_ACTUATOR_HID_FEATURE_SIZE];
    size_t flen = 0u;
    CHECK(asi_actuator_get_feature(&st, ASI_ACTUATOR_REPORT_ID_FEATURE, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(flen == ASI_ACTUATOR_HID_FEATURE_SIZE && fbuf[0] == ASI_ACTUATOR_REPORT_ID_FEATURE && fbuf[1] == 100u);

    fbuf[1] = 75u;  /* 75% gain */
    fbuf[2] = 1u;   /* auto_feedback */
    asi_put_le16(fbuf + 3u, 150u);
    fbuf[5] = ASI_ACTUATOR_FLAG_AUTO_FEEDBACK | ASI_ACTUATOR_FLAG_DEEP_DETENT | ASI_ACTUATOR_FLAG_RELEASE_TICK | 0x80u;
    CHECK(asi_actuator_set_feature(&st, ASI_ACTUATOR_REPORT_ID_FEATURE, fbuf, sizeof(fbuf)) == ASI_OK);
    CHECK(st.gain_pct == 75u && st.press_threshold == 150u);

    /* HID Haptic Output Report -> MTP actuator command -> 84B DockChannel packet */
    uint8_t hid_out[ASI_ACTUATOR_HID_OUTPUT_SIZE];
    hid_out[0] = ASI_ACTUATOR_REPORT_ID_OUTPUT;
    asi_put_le16(hid_out + 1u, ASI_HAPTIC_HID_WAVE_CLICK);
    hid_out[3] = 80u; /* intensity 80% */
    hid_out[4] = 2u;  /* repeat 2 */
    asi_put_le16(hid_out + 5u, 20u); /* 20 ms */

    asi_actuator_cmd_t cmd;
    CHECK(asi_actuator_parse_hid_output(&st, ASI_ACTUATOR_REPORT_ID_OUTPUT, hid_out, sizeof(hid_out), &cmd) == ASI_OK);
    CHECK(cmd.cmd == ASI_ACTUATOR_CMD_TRIGGER && cmd.waveform == ASI_ACTUATOR_WAVE_CLICK &&
          cmd.intensity_pct == 80u && cmd.repeat_count == 2u && cmd.duration_ms == 20u);

    uint8_t mtp_rep[ASI_ACTUATOR_MTP_OUTPUT_SIZE];
    CHECK(asi_actuator_encode_mtp_report(&cmd, st.gain_pct, mtp_rep) == ASI_OK);
    CHECK(mtp_rep[0] == ASI_ACTUATOR_REPORT_ID_OUTPUT && mtp_rep[1] == ASI_ACTUATOR_CMD_TRIGGER);
    CHECK(mtp_rep[2] == ASI_ACTUATOR_WAVE_CLICK && mtp_rep[3] == 60u); /* 80% * 75% = 60% */
    CHECK(mtp_rep[4] == 2u && asi_get_le16(mtp_rep + 5u) == 20u);

    uint8_t pkt[ASI_REAL_DCHID_ACTUATOR_PKT_SIZE];
    CHECK(asi_dchid_build_real_actuator_packet_ex(ASI_REAL_DCHID_IF_ACTUATOR, 9u, mtp_rep, pkt) == ASI_OK);
    CHECK(pkt[0] == 8u && pkt[1] == ASI_REAL_DCHID_CH_CMD &&
          asi_get_le16(pkt + 2u) == 72u && pkt[4] == 9u && pkt[5] == ASI_REAL_DCHID_IF_ACTUATOR);
    CHECK(pkt[8] == ASI_REAL_DCHID_FLAGS_SET_OUTPUT && asi_get_le16(pkt + 10u) == 64u);

    uint32_t sum = 0u;
    for (size_t i = 0u; i < ASI_REAL_DCHID_ACTUATOR_PKT_SIZE; i += 4u) {
        sum += asi_get_le32(pkt + i);
    }
    CHECK(sum == 0xFFFFFFFFu);

    /* Streaming RX feed of actuator ACK */
    asi_real_dchid_rx_t rx;
    asi_real_dchid_rx_reset(&rx);
    size_t consumed = 0u;
    asi_real_dchid_pkt_t parsed;
    CHECK(asi_real_dchid_rx_feed(&rx, pkt, sizeof(pkt), &consumed, &parsed) == ASI_COMPLETE);
    CHECK(consumed == sizeof(pkt));
    CHECK(asi_dchid_is_real_actuator_ack(&parsed, ASI_REAL_DCHID_IF_ACTUATOR));
    CHECK(!asi_dchid_is_real_actuator_ack(&parsed, ASI_REAL_DCHID_IF_KBD));

    /* Force Touch pressure hysteresis (click -> deep press -> release tick) */
    asi_actuator_cmd_t pcmd;
    CHECK(!asi_actuator_eval_pressure(&st, 100u, false, 100u, &pcmd));
    CHECK(asi_actuator_eval_pressure(&st, 160u, true, 120u, &pcmd));
    CHECK(pcmd.waveform == ASI_ACTUATOR_WAVE_CLICK);
    st.trigger_count++;
    CHECK(asi_actuator_eval_pressure(&st, 360u, true, 140u, &pcmd));
    CHECK(pcmd.waveform == ASI_ACTUATOR_WAVE_DEEP_PRESS);
    st.trigger_count++;
    CHECK(asi_actuator_eval_pressure(&st, 50u, false, 160u, &pcmd));
    CHECK(pcmd.waveform == ASI_ACTUATOR_WAVE_TICK);

    /* Input status report & RX status */
    uint8_t rx_stat[8] = { ASI_ACTUATOR_REPORT_ID_INPUT, 0x03u, 0xC8u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    CHECK(asi_actuator_parse_rx_status(&st, rx_stat, sizeof(rx_stat)) == ASI_OK);
    CHECK(st.rx_status_count == 1u && st.last_fw_state == 0x03u && st.last_pressure == 200u);
    uint8_t in_rep[ASI_ACTUATOR_MTP_INPUT_SIZE];
    size_t in_len = 0u;
    CHECK(asi_actuator_build_input_report(&st, in_rep, &in_len) == ASI_OK && in_len == ASI_ACTUATOR_MTP_INPUT_SIZE);
    CHECK(in_rep[0] == ASI_ACTUATOR_REPORT_ID_INPUT && in_rep[2] == 75u);
}

/* ==========================================================================
 * Test 31: Accelerometer/Gyrometer HID Sensors & SPU/EL2 Arbitration (M8a)
 * ========================================================================== */

static void test_motion_sensors_and_telemetry_arbitration(void)
{
    size_t mlen = 0u;
    const uint8_t *m_all   = asi_hid_motion_get_descriptor(ASI_MOTION_MASK_ALL, &mlen);
    CHECK(m_all != NULL && mlen > 200u && m_all[0] == 0x05u && m_all[1] == 0x20u);
    const uint8_t *m_accel = asi_hid_motion_get_descriptor(ASI_MOTION_MASK_ACCEL, &mlen);
    CHECK(m_accel != NULL && mlen > 100u);
    const uint8_t *m_gyro  = asi_hid_motion_get_descriptor(ASI_MOTION_MASK_GYRO, &mlen);
    CHECK(m_gyro != NULL && mlen > 100u);
    CHECK(asi_hid_motion_get_descriptor(ASI_MOTION_MASK_NONE, &mlen) == NULL && mlen == 0u);
    CHECK(asi_motion_input_report_max_size(ASI_MOTION_MASK_ALL) == ASI_MOTION_ACCEL_INPUT_REPORT_SIZE);

    asi_motion_state_t ms;
    asi_motion_init(&ms);

    /* Feature Get/Set for Accel (0x12) & Gyro (0x13) */
    uint8_t fbuf[ASI_MOTION_FEATURE_REPORT_SIZE];
    size_t flen = 0u;
    CHECK(asi_motion_get_feature(&ms, ASI_MOTION_ACCEL_REPORT_ID, fbuf, sizeof(fbuf), &flen) == ASI_OK);
    CHECK(flen == ASI_MOTION_FEATURE_REPORT_SIZE && fbuf[0] == ASI_MOTION_ACCEL_REPORT_ID);
    asi_put_le32(fbuf + 5u, 20u); /* 20 ms */
    asi_put_le16(fbuf + 9u, 50u); /* 50 mg sensitivity */
    CHECK(asi_motion_set_feature(&ms, ASI_MOTION_ACCEL_REPORT_ID, fbuf, sizeof(fbuf)) == ASI_OK);
    CHECK(ms.accel_report_interval_ms == 20u && ms.accel_change_sens_mg == 50u);

    /* Decode raw 12B sample (0, 0, +4096 LSB = 1000 mg; +1024 LSB gyro = 62500 mdps) */
    uint8_t raw12[ASI_ACCEL_RAW12_SIZE];
    memset(raw12, 0, sizeof(raw12));
    asi_put_le16(raw12 + 4u, 4096u);  /* Z accel = +1.000 G -> 1000 mg */
    asi_put_le16(raw12 + 6u, 1024u);  /* X gyro = 62500 mdps (62.5 deg/s) */
    asi_motion_sample_t samp;
    CHECK(asi_motion_decode_accel_sample(&ms, raw12, sizeof(raw12), &samp) == ASI_OK);
    CHECK(samp.accel_valid && samp.gyro_valid);
    CHECK(samp.accel_mg[2] == 1000 && samp.gyro_mdps[0] == 62500);

    /* Decode 0xC1 milli24 sample + 0xC0 tp-accel sample */
    uint8_t c1[ASI_ACCEL_MILLI24_SIZE];
    memset(c1, 0, sizeof(c1));
    c1[0] = ASI_ACCEL_MILLI24_REPORT_ID;
    asi_put_le32(c1 + 4u, (uint32_t)(-500));
    asi_put_le32(c1 + 12u, 1000u);
    asi_put_le32(c1 + 20u, 250000u);
    CHECK(asi_motion_decode_accel_sample(&ms, c1, sizeof(c1), &samp) == ASI_OK);
    CHECK(samp.accel_mg[0] == -500 && samp.accel_mg[2] == 1000 && samp.gyro_mdps[1] == 250000);

    /* Input report & sensitivity threshold gating */
    uint8_t arep[ASI_MOTION_ACCEL_INPUT_REPORT_SIZE];
    uint8_t grep[ASI_MOTION_GYRO_INPUT_REPORT_SIZE];
    size_t alen = 0u, glen = 0u;
    CHECK(asi_motion_should_report_accel(&ms, samp.accel_mg));
    CHECK(asi_motion_build_accel_input(&ms, samp.accel_mg, true, ASI_SENSOR_EVENT_DATA_UPDATED, arep, &alen) == ASI_OK);
    CHECK(alen == ASI_MOTION_ACCEL_INPUT_REPORT_SIZE && arep[0] == ASI_MOTION_ACCEL_REPORT_ID && arep[1] == ASI_SENSOR_STATE_READY);
    CHECK(asi_motion_build_gyro_input(&ms, samp.gyro_mdps, true, ASI_SENSOR_EVENT_DATA_UPDATED, grep, &glen) == ASI_OK);
    CHECK(glen == ASI_MOTION_GYRO_INPUT_REPORT_SIZE && grep[0] == ASI_MOTION_GYRO_REPORT_ID && grep[1] == ASI_SENSOR_STATE_READY);

    int32_t small_delta[3] = { -490, 0, 1005 }; /* < 50 mg delta -> suppressed */
    CHECK(!asi_motion_should_report_accel(&ms, small_delta));
    int32_t big_delta[3] = { -400, 0, 1005 };   /* 100 mg delta >= 50 mg -> emit */
    CHECK(asi_motion_should_report_accel(&ms, big_delta));

    /* SPU/SMC ALS & Lid decode + 0xF4008000 EL2 fallback arbitration */
    uint8_t spu_als[5] = { ASI_STM_SPU_REPORT_ALS_ID, 0xA0u, 0x01u, 0x00u, 0x00u }; /* 416 lux */
    uint8_t spu_lid[2] = { ASI_STM_SPU_REPORT_LID_ID, 1u };
    bool is_als = false, is_lid = false, lid_closed = false;
    uint32_t lux = 0u;
    CHECK(asi_sensor_decode_stm_als_lid(spu_als, sizeof(spu_als), &is_als, &lux, &is_lid, &lid_closed) == ASI_OK);
    CHECK(is_als && !is_lid && lux == 416u);
    CHECK(asi_sensor_decode_stm_als_lid(spu_lid, sizeof(spu_lid), &is_als, &lux, &is_lid, &lid_closed) == ASI_OK);
    CHECK(is_lid && !is_als && lid_closed);

    asi_sensor_arb_input_t arb_in;
    asi_sensor_arb_result_t arb_out;
    memset(&arb_in, 0, sizeof(arb_in));
    arb_in.prefer_native  = true;
    arb_in.el2_als_lux    = 250u;
    arb_in.el2_lid_raw    = 0u;
    arb_in.el2_hinge_ddeg = 1150u;
    /* Without SPU/SMC, falls back cleanly to 0xF4008000 EL2 shim */
    asi_sensor_arbitrate_telemetry(&arb_in, &arb_out);
    CHECK(arb_out.als_source == ASI_SENSOR_SRC_EL2_SHIM && arb_out.als_lux == 250u);
    CHECK(arb_out.lid_source == ASI_SENSOR_SRC_EL2_SHIM && arb_out.lid_valid && !arb_out.lid_closed);
    CHECK(arb_out.hinge_ddeg == 1150u);

    /* With SPU valid + prefer_native, promotes SPU native */
    arb_in.spu_als_valid  = true;
    arb_in.spu_als_lux    = 416u;
    arb_in.spu_lid_valid  = true;
    arb_in.spu_lid_closed = true;
    asi_sensor_arbitrate_telemetry(&arb_in, &arb_out);
    CHECK(arb_out.als_source == ASI_SENSOR_SRC_SPU_NATIVE && arb_out.als_lux == 416u);
    CHECK(arb_out.lid_source == ASI_SENSOR_SRC_SPU_NATIVE && arb_out.lid_closed);
}

/* ==========================================================================
 * Test 32: SMBIOS SystemSKU/SystemVersion Resolution, Deferred 0xD9 State
 *          Machine & Dynamic Anti-Wall Auto-Expand Guard (1.0.0.17)
 * ========================================================================== */

typedef struct {
    uint32_t tx_free;
    uint32_t tx_words[32];
    size_t   tx_word_count;
} sim_d9_tx_t;

static uint32_t sim_d9_tx_rd32(void *ctx, uint64_t addr)
{
    sim_d9_tx_t *s = (sim_d9_tx_t *)ctx;
    if (addr == ASI_REAL_DC_DATA_TX_FREE) {
        return s->tx_free;
    }
    return 0u;
}

static void sim_d9_tx_wr32(void *ctx, uint64_t addr, uint32_t val)
{
    sim_d9_tx_t *s = (sim_d9_tx_t *)ctx;
    if (addr == ASI_REAL_DC_DATA_TX32 && s->tx_word_count < 32u) {
        s->tx_words[s->tx_word_count++] = val;
        if (s->tx_free >= 4u && s->tx_free != 0xFFFFFFFFu) {
            s->tx_free -= 4u;
        }
    }
}

static void test_smbios_profile_deferred_d9_and_anti_wall_auto_expand(void)
{
    /* 1. SMBIOS resolution: SystemSKU first -> SystemSkuNumber fallback;
     *    SystemVersion first (UEFI Mac16,13) -> SystemProductName fallback */
    const asi_input_board_profile_t *p;

    /* Real M4 Air 15.3" UEFI SMBIOS: SystemSKU="J715AP", SystemVersion="Mac16,13",
     * SystemProductName="MacBook Air (15-inch, M4, 2025)" -> MUST resolve j615! */
    p = asi_input_resolve_board_profile_smbios(
        "J715AP", NULL, "Mac16,13", "MacBook Air (15-inch, M4, 2025)",
        NULL, "T8132", 0x52u, 10u, ASI_T8132_DC_MTP_IRQ_BASE);
    CHECK(p != NULL && strcmp(p->board_id, "j615") == 0);
    CHECK(p->tp_width_hmm == 13500u && p->tp_height_hmm == 8400u);
    CHECK(p->tp_min_x == -6800 && p->tp_max_x == 6800);
    CHECK(p->tp_min_y == -200 && p->tp_max_y == 8100);

    /* SystemSKU absent, SystemSkuNumber present -> fallback to SystemSkuNumber */
    p = asi_input_resolve_board_profile_smbios(
        NULL, "J715", NULL, "MacBook Air",
        NULL, "T8132", 0x52u, 10u, ASI_T8132_DC_MTP_IRQ_BASE);
    CHECK(p != NULL && strcmp(p->board_id, "j615") == 0);

    /* SystemSKU garbage/unknown, SystemSkuNumber valid -> fallback to SystemSkuNumber */
    p = asi_input_resolve_board_profile_smbios(
        "Default string", "J415AP", "1.0", "MacBook Air",
        NULL, "T8112", 0x32u, 8u, ASI_T8112_DC_MTP_IRQ_BASE);
    CHECK(p != NULL && strcmp(p->board_id, "j415") == 0);

    /* Both SKU fields absent; SystemVersion="Mac16,13" while SystemProductName is prose */
    p = asi_input_resolve_board_profile_smbios(
        "", "", "Mac16,13", "MacBook Air (15-inch, M4, 2025)",
        NULL, "T8132", 0x52u, 10u, ASI_T8132_DC_MTP_IRQ_BASE);
    CHECK(p != NULL && strcmp(p->board_id, "j615") == 0);

    /* SystemVersion="1.0" (misses table), SystemProductName="Mac16,13" -> fallback matches! */
    p = asi_input_resolve_board_profile_smbios(
        NULL, NULL, "1.0", "Mac16,13",
        NULL, "T8132", 0x52u, 10u, ASI_T8132_DC_MTP_IRQ_BASE);
    CHECK(p != NULL && strcmp(p->board_id, "j615") == 0);

    /* SystemVersion="Mac14,2" -> J413 with updated full-glass bounds */
    p = asi_input_resolve_board_profile_smbios(
        NULL, NULL, "Mac14,2", "MacBook Air (M2, 2022)",
        NULL, NULL, 0u, 0u, 0ULL);
    CHECK(p != NULL && strcmp(p->board_id, "j413") == 0);
    CHECK(p->tp_min_x == -6400 && p->tp_max_x == 6400 &&
          p->tp_min_y == -200 && p->tp_max_y == 7500);

    /* Registry BoardId override beats BIOS SystemSKU */
    p = asi_input_resolve_board_profile_smbios(
        "J613", NULL, "Mac16,12", "MacBook Air",
        "J604", "T8132", 0x52u, 10u, ASI_T8132_DC_MTP_IRQ_BASE);
    CHECK(p != NULL && strcmp(p->board_id, "j604") == 0);

    /* Unsuffixed J616 disambiguated via SystemVersion="Mac16,7" -> j616s */
    p = asi_input_resolve_board_profile_smbios(
        "J616", NULL, "Mac16,7", "MacBook Pro",
        NULL, NULL, 0u, 0u, 0ULL);
    CHECK(p != NULL && strcmp(p->board_id, "j616s") == 0);

    /* 2. Deferred 0xD9 state transitions (safe post-0x75 non-blocking TX) */
    asi_d9_calib_state_t d9_st;
    sim_d9_tx_t sim_tx;
    asi_mmio_ops_t mmio = {
        .read32  = sim_d9_tx_rd32,
        .write32 = sim_d9_tx_wr32,
        .read64  = NULL,
        .write64 = NULL,
        .ctx     = &sim_tx
    };

    asi_d9_calib_init(&d9_st);
    CHECK(!d9_st.dims_from_d9 && !d9_st.deferred_sent && d9_st.deferred_attempts == 0u);

    /* 2a. Unready / full TX FIFO (0, 0xFFFFFFFF, 20 < 24) MUST NOT write TX32 or mark sent */
    memset(&sim_tx, 0, sizeof(sim_tx));
    sim_tx.tx_free = 0u;
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_ERR_FULL);
    CHECK(!d9_st.deferred_sent && sim_tx.tx_word_count == 0u && d9_st.deferred_attempts == 1u);

    sim_tx.tx_free = 0xFFFFFFFFu;
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_ERR_FULL);
    CHECK(!d9_st.deferred_sent && sim_tx.tx_word_count == 0u && d9_st.deferred_attempts == 2u);

    sim_tx.tx_free = 20u;
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_ERR_FULL);
    CHECK(!d9_st.deferred_sent && sim_tx.tx_word_count == 0u && d9_st.deferred_attempts == 3u);

    /* 2b. Live TX FIFO ready (512B >= 24B) on first 0x75 -> transmits ONE 24B 0xD9 packet */
    sim_tx.tx_free = 512u;
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_COMPLETE);
    CHECK(d9_st.deferred_sent && !d9_st.dims_from_d9);
    CHECK(sim_tx.tx_word_count == 6u); /* 24 bytes / 4 bytes per word */

    /* Verify wire packet bytes and LE32 ones'-complement checksum == 0xFFFFFFFF */
    uint8_t sent_wire[24];
    uint32_t wsum = 0u;
    for (size_t wi = 0u; wi < 6u; ++wi) {
        asi_put_le32(sent_wire + wi * 4u, sim_tx.tx_words[wi]);
        wsum += sim_tx.tx_words[wi];
    }
    CHECK(wsum == 0xFFFFFFFFu);
    CHECK(sent_wire[0] == 8u && sent_wire[1] == ASI_REAL_DCHID_CH_CMD);
    CHECK(sent_wire[5] == ASI_REAL_DCHID_IF_MT);
    CHECK(sent_wire[8] == ASI_REAL_DCHID_FLAGS_GET_FEATURE && sent_wire[16] == 0xD9u);

    /* 2c. Subsequent 0x75 frames MUST NOT duplicate TX */
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_OK);
    CHECK(sim_tx.tx_word_count == 6u);

    /* 2d. D0 wake before 0xD9 ACK resets deferred_sent so wake gets a fresh query */
    asi_d9_calib_on_d0_entry(&d9_st);
    CHECK(!d9_st.deferred_sent && d9_st.deferred_attempts == 0u && !d9_st.dims_from_d9);
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_COMPLETE);
    CHECK(d9_st.deferred_sent && sim_tx.tx_word_count == 12u);

    /* 2e. Once 0xD9 ACK is applied, dims_from_d9 stays locked across D0 wake with zero TX */
    asi_d9_calib_mark_applied(&d9_st);
    CHECK(d9_st.dims_from_d9);
    asi_d9_calib_on_d0_entry(&d9_st);
    CHECK(d9_st.dims_from_d9);
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_OK);
    CHECK(sim_tx.tx_word_count == 12u);

    /* 2f. Bounded retry cap stops attempting after ASI_DC_D9_DEFERRED_MAX_ATTEMPTS */
    asi_d9_calib_init(&d9_st);
    sim_tx.tx_free = 0u;
    sim_tx.tx_word_count = 0u;
    for (uint32_t a = 0u; a < ASI_DC_D9_DEFERRED_MAX_ATTEMPTS; ++a) {
        CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_ERR_FULL);
    }
    CHECK(d9_st.deferred_attempts == ASI_DC_D9_DEFERRED_MAX_ATTEMPTS);
    sim_tx.tx_free = 512u; /* Even if FIFO later opens, capped until D0 wake */
    CHECK(asi_d9_calib_try_send_deferred(&d9_st, &mmio, 0u) == ASI_ERR_FULL);
    CHECK(!d9_st.deferred_sent && sim_tx.tx_word_count == 0u);

    /* 3. Dynamic anti-wall auto-expand guard (asi_ptp_axes_auto_expand) */
    asi_trackpad_dims_t tight_dims;
    asi_trackpad_axes_t axes;
    memset(&tight_dims, 0, sizeof(tight_dims));
    tight_dims.width_hundredths_mm  = 11500u;
    tight_dims.height_hundredths_mm = 7600u;
    tight_dims.min_x = -5400;
    tight_dims.max_x =  5400;
    tight_dims.min_y =  -200;
    tight_dims.max_y =  7000;
    tight_dims.valid = true;
    CHECK(asi_trackpad_axes_from_dims(&tight_dims, &axes) == ASI_OK);

    /* In-range finger -> no expansion */
    CHECK(!asi_ptp_axes_auto_expand(&axes, 0, 3400));
    CHECK(!asi_ptp_axes_auto_expand(&axes, -5400, -200));
    CHECK(!asi_ptp_axes_auto_expand(&axes, 5400, 7000));
    CHECK(axes.x.logical_min == -5400 && axes.x.logical_max == 5400);
    CHECK(axes.y.logical_min == -200  && axes.y.logical_max == 7000);

    /* Out-of-sanity-range sensor glitches (> 16384 or < -16384) MUST be ignored */
    CHECK(!asi_ptp_axes_auto_expand(&axes, 16385, 3000));
    CHECK(!asi_ptp_axes_auto_expand(&axes, -16385, 3000));
    CHECK(!asi_ptp_axes_auto_expand(&axes, 0, 32767));
    CHECK(!asi_ptp_axes_auto_expand(&axes, 0, -32768));
    CHECK(axes.x.logical_min == -5400 && axes.x.logical_max == 5400);
    CHECK(axes.y.logical_min == -200  && axes.y.logical_max == 7000);

    /* Invalid/NULL axes safely return false */
    CHECK(!asi_ptp_axes_auto_expand(NULL, 6000, 7500));
    asi_trackpad_axes_t bad_axes;
    memset(&bad_axes, 0, sizeof(bad_axes));
    CHECK(!asi_ptp_axes_auto_expand(&bad_axes, 6000, 7500));

    /* Confident finger crossing past all 4 walls expands dynamically -> ZERO clamping wall! */
    CHECK(asi_ptp_axes_auto_expand(&axes, 6850, 8150));
    CHECK(axes.x.logical_min == -5400 && axes.x.logical_max == 6850);
    CHECK(axes.y.logical_min == -200  && axes.y.logical_max == 8150);

    CHECK(asi_ptp_axes_auto_expand(&axes, -6900, -450));
    CHECK(axes.x.logical_min == -6900 && axes.x.logical_max == 6850);
    CHECK(axes.y.logical_min == -450  && axes.y.logical_max == 8150);

    /* Verify PTP encoding across newly expanded range never hits a wall at +5400/+7000 */
    asi_ptp_feature_state_t feat;
    bool neutral_req = false;
    uint8_t set_ptp[2] = { ASI_PTP_REPORT_INPUT_MODE, ASI_PTP_INPUT_MODE_PTP };
    asi_ptp_feature_init(&feat);
    CHECK(asi_ptp_set_feature(&feat, ASI_PTP_REPORT_INPUT_MODE,
                              set_ptp, sizeof(set_ptp), false, &neutral_req) == ASI_OK);

    asi_ptp_frame_t f_mid, f_edge;
    uint8_t rep_mid[ASI_PTP_INPUT_REPORT_SIZE];
    uint8_t rep_edge[ASI_PTP_INPUT_REPORT_SIZE];
    size_t rlen = 0u;
    memset(&f_mid, 0, sizeof(f_mid));
    f_mid.count = 1u; f_mid.active_count = 1u;
    f_mid.contacts[0].tip = true; f_mid.contacts[0].confidence = true;
    f_mid.contacts[0].id = 0u; f_mid.contacts[0].x = 5400; f_mid.contacts[0].y = 7000;

    memset(&f_edge, 0, sizeof(f_edge));
    f_edge.count = 1u; f_edge.active_count = 1u;
    f_edge.contacts[0].tip = true; f_edge.contacts[0].confidence = true;
    f_edge.contacts[0].id = 0u; f_edge.contacts[0].x = 6850; f_edge.contacts[0].y = 8150;

    CHECK(asi_ptp_encode_input(&axes, &f_mid, 100u, &feat, rep_mid, sizeof(rep_mid), &rlen) == ASI_OK);
    CHECK(asi_ptp_encode_input(&axes, &f_edge, 110u, &feat, rep_edge, sizeof(rep_edge), &rlen) == ASI_OK);
    /* Old wall (+5400, +7000) is strictly interior; real edge (+6850, +8150) reaches (4095, 0)! */
    CHECK(asi_get_le16(rep_mid + 3u) < 4095u && asi_get_le16(rep_mid + 5u) > 0u);
    CHECK(asi_get_le16(rep_edge + 3u) == 4095u && asi_get_le16(rep_edge + 5u) == 0u);

    /* Exact sanity limit +/-16384 is accepted */
    CHECK(asi_ptp_axes_auto_expand(&axes, 16384, -16384));
    CHECK(axes.x.logical_max == 16384 && axes.y.logical_min == -16384);
}

/* ==========================================================================
 * Test 33: Non-Shift Chord Guard (Ctrl+F5 / Alt+F4 in FnMode=1) &
 *          F5/F6 Keyboard Backlight Hold-to-Repeat State Machine (1.0.0.18)
 * ========================================================================== */

static void test_cmd_mod_chord_guard_and_kbd_backlight_hold_repeat(void)
{
    asi_kbd_state_t kbd;
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    uint8_t crep[ASI_CONSUMER_HID_REPORT_SIZE];
    const uint8_t empty[10] = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x00u };

    /* 1. FnMode=1 (Mac Media default): Ctrl+F5 and Alt+F4 pass through as raw F-keys */
    asi_kbd_state_init(&kbd);
    CHECK(asi_kbd_get_fn_mode(&kbd) == ASI_FN_MODE_MAC_MEDIA);

    /* 1a. LCtrl+F5 -> raw LCtrl + F5 (0x3E), ZERO backlight step or repeat */
    {
        const uint8_t lctrl_only[10] = { 0x01u, ASI_HID_MOD_LCTRL, 0, 0, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t lctrl_f5[10]   = { 0x01u, ASI_HID_MOD_LCTRL, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t f5_only[10]    = { 0x01u, 0, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };

        CHECK(asi_hid_kbd_translate(&kbd, lctrl_only, sizeof(lctrl_only), krep) == ASI_OK);
        CHECK(asi_hid_kbd_translate(&kbd, lctrl_f5, sizeof(lctrl_f5), krep) == ASI_OK);
        CHECK(krep[0] == ASI_KBD_REPORT_ID);
        CHECK(krep[1] == ASI_HID_MOD_LCTRL);
        CHECK(krep[3] == ASI_HID_KEY_F5);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));

        /* Releasing LCtrl before F5 keeps F5 latched as raw F5 (no spurious dim!) */
        CHECK(asi_hid_kbd_translate(&kbd, f5_only, sizeof(f5_only), krep) == ASI_OK);
        CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_F5);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 1b. RCtrl+F5 -> raw RCtrl + F5, ZERO backlight step */
    {
        const uint8_t rctrl_f5[10] = { 0x01u, ASI_HID_MOD_RCTRL, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, rctrl_f5, sizeof(rctrl_f5), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_RCTRL && krep[3] == ASI_HID_KEY_F5);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 1c. LAlt+F4 & RAlt+F4 -> raw Alt + F4 (0x3D), ZERO Win+S synthesis! */
    {
        const uint8_t lalt_f4[10] = { 0x01u, ASI_HID_MOD_LALT, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t ralt_f4[10] = { 0x01u, ASI_HID_MOD_RALT, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };

        CHECK(asi_hid_kbd_translate(&kbd, lalt_f4, sizeof(lalt_f4), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LALT);
        CHECK(krep[3] == ASI_HID_KEY_F4);
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        CHECK(asi_hid_kbd_translate(&kbd, ralt_f4, sizeof(ralt_f4), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_RALT);
        CHECK(krep[3] == ASI_HID_KEY_F4);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 1d. Win+F3, Ctrl+Shift+F5, Ctrl+Alt+F12 -> all pass through as raw F-keys */
    {
        const uint8_t win_f3[10]    = { 0x01u, ASI_HID_MOD_LGUI, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t cs_f5[10]     = { 0x01u, ASI_HID_MOD_LCTRL | ASI_HID_MOD_LSHIFT, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t ca_f12[10]    = { 0x01u, ASI_HID_MOD_LCTRL | ASI_HID_MOD_LALT, 0, ASI_HID_KEY_F12, 0, 0, 0, 0, 0, 0x00u };

        CHECK(asi_hid_kbd_translate(&kbd, win_f3, sizeof(win_f3), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_F3);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        CHECK(asi_hid_kbd_translate(&kbd, cs_f5, sizeof(cs_f5), krep) == ASI_OK);
        CHECK(krep[1] == (ASI_HID_MOD_LCTRL | ASI_HID_MOD_LSHIFT) && krep[3] == ASI_HID_KEY_F5);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        CHECK(asi_hid_kbd_translate(&kbd, ca_f12, sizeof(ca_f12), krep) == ASI_OK);
        CHECK(krep[1] == (ASI_HID_MOD_LCTRL | ASI_HID_MOD_LALT) && krep[3] == ASI_HID_KEY_F12);
        CHECK(!asi_hid_kbd_build_consumer_report(&kbd, crep));
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 1e. Shift-only + F5 (non-0xDD modifier) still follows media mode in FnMode=1 */
    {
        const uint8_t shift_f5[10] = { 0x01u, ASI_HID_MOD_LSHIFT, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        CHECK(asi_hid_kbd_translate(&kbd, shift_f5, sizeof(shift_f5), krep) == ASI_OK);
        CHECK(krep[1] == ASI_HID_MOD_LSHIFT && krep[3] == ASI_HID_KEY_NONE);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_DOWN);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
    }

    /* 2. F5/F6 hold-to-repeat in FnMode=1: immediate step, 400 ms delay, 100 ms cadence */
    {
        const uint8_t bare_f6[10]  = { 0x01u, 0, 0, ASI_HID_KEY_F6, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t bare_f5[10]  = { 0x01u, 0, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t f5_ctrl[10]  = { 0x01u, ASI_HID_MOD_LCTRL, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        uint32_t bl = 0u;
        int8_t step;

        /* Press bare F6 at t=0 ms -> immediate step (0 -> 26), anchor repeat at t=0 */
        CHECK(asi_hid_kbd_translate(&kbd, bare_f6, sizeof(bare_f6), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_NONE);
        step = asi_hid_kbd_take_backlight_step(&kbd);
        CHECK(step == ASI_KBD_BL_STEP_UP);
        bl = asi_kbd_backlight_step_level255(bl, step);
        CHECK(bl == 26u);
        CHECK(asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 0ULL) == ASI_KBD_BL_STEP_NONE);

        /* Hold through 399 ms -> no repeat yet */
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 100ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 399ULL) == ASI_KBD_BL_STEP_NONE);

        /* At 400 ms -> first repeat fires (+1 -> 51) */
        step = asi_hid_kbd_backlight_repeat_tick(&kbd, 400ULL);
        CHECK(step == ASI_KBD_BL_STEP_UP);
        bl = asi_kbd_backlight_step_level255(bl, step);
        CHECK(bl == 51u);

        /* Next 99 ms -> no repeat; at +100 ms intervals -> repeats smoothly to 255 */
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 499ULL) == ASI_KBD_BL_STEP_NONE);
        uint64_t t = 500ULL;
        for (int i = 0; i < 8; ++i, t += 100ULL) {
            step = asi_hid_kbd_backlight_repeat_tick(&kbd, t);
            CHECK(step == ASI_KBD_BL_STEP_UP);
            bl = asi_kbd_backlight_step_level255(bl, step);
        }
        CHECK(bl == 255u);
        /* Clamps cleanly at 255 */
        step = asi_hid_kbd_backlight_repeat_tick(&kbd, t);
        CHECK(step == ASI_KBD_BL_STEP_UP);
        CHECK(asi_kbd_backlight_step_level255(bl, step) == 255u);

        /* Release F6 -> immediately stops repeat */
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, t + 100ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, t + 500ULL) == ASI_KBD_BL_STEP_NONE);

        /* Hold bare F5 at t=2000 ms, then press Ctrl mid-hold -> immediately cancels repeat */
        CHECK(asi_hid_kbd_translate(&kbd, bare_f5, sizeof(bare_f5), krep) == ASI_OK);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_DOWN);
        CHECK(asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 2000ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 2400ULL) == ASI_KBD_BL_STEP_DOWN);

        CHECK(asi_hid_kbd_translate(&kbd, f5_ctrl, sizeof(f5_ctrl), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 2500ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 3000ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 3. FnMode=0 (Standard): Fn+F5 / Fn+F6 hold-to-repeat + Fn release mid-hold cancels */
    asi_kbd_set_fn_mode(&kbd, ASI_FN_MODE_STANDARD);
    {
        const uint8_t fn_f5[10]   = { 0x01u, 0, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x01u };
        const uint8_t f5_fnup[10] = { 0x01u, 0, 0, ASI_HID_KEY_F5, 0, 0, 0, 0, 0, 0x00u };
        const uint8_t fn_f6[10]   = { 0x01u, 0, 0, ASI_HID_KEY_F6, 0, 0, 0, 0, 0, 0x01u };
        const uint8_t ov[10]      = { 0x01u, 0, 0, ASI_HID_KEY_ERR_ROLLOVER, 1, 1, 1, 1, 1, 0x01u };

        /* Fn+F5 press -> immediate -1 step, 400 ms delay, 100 ms repeat */
        CHECK(asi_hid_kbd_translate(&kbd, fn_f5, sizeof(fn_f5), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_NONE);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_DOWN);
        CHECK(asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 5000ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 5399ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 5400ULL) == ASI_KBD_BL_STEP_DOWN);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 5500ULL) == ASI_KBD_BL_STEP_DOWN);

        /* Release Fn while still holding F5 -> F5 stays suppressed AND repeat stops */
        CHECK(asi_hid_kbd_translate(&kbd, f5_fnup, sizeof(f5_fnup), krep) == ASI_OK);
        CHECK(krep[3] == ASI_HID_KEY_NONE);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 5600ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

        /* Fn+F6 hold + phantom rollover -> cancels repeat cleanly */
        CHECK(asi_hid_kbd_translate(&kbd, fn_f6, sizeof(fn_f6), krep) == ASI_OK);
        CHECK(asi_hid_kbd_take_backlight_step(&kbd) == ASI_KBD_BL_STEP_UP);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 6000ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 6400ULL) == ASI_KBD_BL_STEP_UP);
        CHECK(asi_hid_kbd_translate(&kbd, ov, sizeof(ov), krep) == ASI_OK);
        CHECK(!asi_hid_kbd_backlight_repeat_active(&kbd));
        CHECK(asi_hid_kbd_backlight_repeat_tick(&kbd, 6500ULL) == ASI_KBD_BL_STEP_NONE);
        CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
    }

    /* 4. NULL safety */
    CHECK(!asi_hid_kbd_backlight_repeat_active(NULL));
    CHECK(asi_hid_kbd_backlight_repeat_tick(NULL, 1000ULL) == ASI_KBD_BL_STEP_NONE);
}

/* ==========================================================================
 * Test 34: PTP 5-Finger Freed-Contact-ID Promotion (No 6-Finger Starvation)
 * ========================================================================== */

static void test_ptp_5finger_freed_contact_id_promotion(void)
{
    asi_mt_tracker_t tracker;
    asi_mt_frame_t mt;
    asi_ptp_frame_t ptp;

    asi_mt_tracker_reset(&tracker);

    /* Frame 1: 6 fingers down -> 5 admitted (IDs 0..4), 6th suppressed */
    memset(&mt, 0, sizeof(mt));
    mt.count = 6u;
    mt.contacts[0] = (asi_mt_contact_t){ .x = -5000, .y = 1000, .touch_major = 600u, .confident = true };
    mt.contacts[1] = (asi_mt_contact_t){ .x = -3000, .y = 2000, .touch_major = 600u, .confident = true };
    mt.contacts[2] = (asi_mt_contact_t){ .x = -1000, .y = 3000, .touch_major = 600u, .confident = true };
    mt.contacts[3] = (asi_mt_contact_t){ .x =  1000, .y = 4000, .touch_major = 600u, .confident = true };
    mt.contacts[4] = (asi_mt_contact_t){ .x =  3000, .y = 5000, .touch_major = 600u, .confident = true };
    mt.contacts[5] = (asi_mt_contact_t){ .x =  5000, .y = 6000, .touch_major = 600u, .confident = true };

    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(ptp.count == 5u && ptp.active_count == 5u && ptp.suppressed_count == 1u);

    /* Frame 2: Finger 0 lifts, remaining 5 stay down (including suppressed 6th finger).
     * ID 0 MUST emit TipSwitch=0 in Frame 2 and NOT be reused in the same HID report. */
    memset(&mt, 0, sizeof(mt));
    mt.count = 5u;
    mt.contacts[0] = (asi_mt_contact_t){ .x = -2980, .y = 2010, .touch_major = 600u, .confident = true };
    mt.contacts[1] = (asi_mt_contact_t){ .x =  -990, .y = 3010, .touch_major = 600u, .confident = true };
    mt.contacts[2] = (asi_mt_contact_t){ .x =  1010, .y = 4010, .touch_major = 600u, .confident = true };
    mt.contacts[3] = (asi_mt_contact_t){ .x =  3010, .y = 5010, .touch_major = 600u, .confident = true };
    mt.contacts[4] = (asi_mt_contact_t){ .x =  5010, .y = 6010, .touch_major = 600u, .confident = true };

    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(ptp.count == 5u && ptp.active_count == 4u && ptp.suppressed_count == 1u);
    CHECK(ptp.contacts[0].id == 0u && !ptp.contacts[0].tip);

    /* Frame 3: Same 5 fingers remain on surface -> freed ID 0 MUST promote 6th finger! */
    mt.contacts[4].x = 5020;
    mt.contacts[4].y = 6020;
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(ptp.count == 5u && ptp.active_count == 5u && ptp.suppressed_count == 0u);
    CHECK(ptp.contacts[0].id == 0u && ptp.contacts[0].tip &&
          ptp.contacts[0].x == 5020 && ptp.contacts[0].y == 6020);
    for (uint8_t i = 1u; i < 5u; ++i) {
        CHECK(ptp.contacts[i].id == i && ptp.contacts[i].tip);
    }

    /* 7 fingers down -> 2 lift -> next frame promotes BOTH waiting fingers cleanly */
    asi_mt_tracker_reset(&tracker);
    memset(&mt, 0, sizeof(mt));
    mt.count = 7u;
    for (uint8_t i = 0u; i < 7u; ++i) {
        mt.contacts[i] = (asi_mt_contact_t){
            .x = (int32_t)(-6000 + (int32_t)i * 2000),
            .y = (int32_t)(1000 + (int32_t)i * 500),
            .touch_major = 600u,
            .confident = true
        };
    }
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(ptp.active_count == 5u && ptp.suppressed_count == 2u);

    /* Lift fingers 0 and 1 (5 remain including the 2 suppressed fingers) */
    memmove(&mt.contacts[0], &mt.contacts[2], 5u * sizeof(asi_mt_contact_t));
    mt.count = 5u;
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(ptp.active_count == 3u && ptp.suppressed_count == 2u);

    /* Next frame promotes both suppressed fingers into freed IDs 0 and 1 */
    CHECK(asi_mt_tracker_update(&tracker, &mt, &ptp) == ASI_OK);
    CHECK(ptp.count == 5u && ptp.active_count == 5u && ptp.suppressed_count == 0u);
}

/* ==========================================================================
 * Test 35: Bottom-Origin Corner Right-Click (Mac16,13 J615/J715 Geometry)
 * ========================================================================== */

static void test_bottom_origin_corner_right_click_mac16_13(void)
{
    asi_mtp75_state_t tp;
    asi_mtp75_output_t out;
    uint8_t pkt[ASI_MTP75_HEADER_SIZE + ASI_MTP75_FINGER_STRIDE];

    asi_mtp75_init(&tp);
    /* Mac16,13 (15.3" M4 Air) bottom-origin sensor bounds: X=[-6800..6800], Y=[-200..8100] */
    asi_mtp75_set_bounds(&tp, -6800, 6800, -200, 8100);
    tp.corner_right_click = true;

    /* 1. Bottom-right corner click at (4000, +400): positive Y in bottom quarter
     *    (-200 + 8300/4 = +1875) MUST trigger BTN_RIGHT (broken with hardcoded y < -1500!) */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 4000, 400, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 100u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_RIGHT);

    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 120u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == 0u);

    /* 2. Upper-right click at (4000, +5000) -> above bottom quarter -> BTN_LEFT */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 4000, 5000, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 200u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);

    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 220u, &out) == ASI_OK);

    /* 3. Bottom-left click at (-4000, +400) -> BTN_LEFT */
    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, -4000, 400, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 300u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);

    mtp75_init_frame(pkt, sizeof(pkt), 0u, false);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 320u, &out) == ASI_OK);

    /* 4. Disabled corner_right_click -> bottom-right clicks as BTN_LEFT */
    tp.corner_right_click = false;
    mtp75_init_frame(pkt, sizeof(pkt), 1u, true);
    mtp75_set_finger(pkt, 0u, 4u, 0u, 4000, 400, 600);
    CHECK(asi_mtp75_process(&tp, pkt, sizeof(pkt), 400u, &out) == ASI_OK);
    CHECK(out.count == 1u && out.reports[0][1] == ASI_MTP75_BTN_LEFT);
}

/* ==========================================================================
 * Test 36: DockChannel CRC Rescan, hdr[6..7]==0 Guard & TX32/RX32 Offsets
 * ========================================================================== */

static void test_dockchannel_crc_rescan_hdr67_and_mmio_offsets(void)
{
    /* 1. Verify DockChannel TX32/RX32 register offsets match real Apple hardware */
    CHECK(ASI_DC_DATA_TX32 == 0x0010u && ASI_DC_DATA_TX32 == ASI_REAL_DC_DATA_TX32);
    CHECK(ASI_DC_DATA_RX32 == 0x0028u && ASI_DC_DATA_RX32 == ASI_REAL_DC_DATA_RX32);

    /* 2. Reject headers with non-zero reserved hdr[6..7] and sync cleanly to next packet */
    {
        uint8_t buf[128];
        size_t len = 0u;
        uint8_t kbd_pay[10] = { ASI_KBD_REPORT_ID, 0, 0, ASI_HID_KEY_A, 0, 0, 0, 0, 0, 0 };
        /* Bogus 8-byte header with hdr[6]=0x01 (must be rejected in Phase 1!) */
        buf[len++] = 8u;
        buf[len++] = ASI_REAL_DCHID_CH_REPORT;
        buf[len++] = 16u;
        buf[len++] = 0u;
        buf[len++] = 0u;
        buf[len++] = ASI_REAL_DCHID_IF_KBD;
        buf[len++] = 0x01u; /* non-zero hdr[6] */
        buf[len++] = 0x00u;
        len += build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 5u, ASI_REAL_DCHID_IF_KBD,
                                         0u, 0u, kbd_pay, (uint16_t)sizeof(kbd_pay),
                                         buf + len, sizeof(buf) - len);

        asi_real_dchid_rx_t rx;
        asi_real_dchid_pkt_t pkt;
        size_t consumed = 0u;
        memset(&rx, 0, sizeof(rx));
        asi_real_dchid_rx_reset(&rx);

        CHECK(asi_real_dchid_rx_feed(&rx, buf, len, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(rx.checksum_errors == 0u && rx.resync_count == 8u);
        CHECK(pkt.seq == 5u && pkt.iface == ASI_REAL_DCHID_IF_KBD && pkt.payload[3] == ASI_HID_KEY_A);
    }

    /* 3. CRC rescan recovers COMPLETE valid packet embedded inside false-positive header body */
    {
        uint8_t buf[256];
        size_t len = 0u;
        uint8_t kbd_pay[10] = { ASI_KBD_REPORT_ID, ASI_HID_MOD_LCTRL, 0, ASI_HID_KEY_ENTER, 0, 0, 0, 0, 0, 0 };
        uint8_t valid_pkt[64];
        size_t valid_len = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 11u, ASI_REAL_DCHID_IF_KBD,
                                                     0u, 0u, kbd_pay, (uint16_t)sizeof(kbd_pay),
                                                     valid_pkt, sizeof(valid_pkt));
        CHECK(valid_len == 32u);

        /* False-positive outer header claiming pkt_len=48 (body_need=52) swallows 3 noise bytes
         * + COMPLETE 32-byte valid_pkt + 17 trailing noise bytes! */
        buf[len++] = 8u;
        buf[len++] = ASI_REAL_DCHID_CH_REPORT;
        buf[len++] = 48u;
        buf[len++] = 0u;
        buf[len++] = 99u;
        buf[len++] = ASI_REAL_DCHID_IF_MT;
        buf[len++] = 0u;
        buf[len++] = 0u;
        buf[len++] = 0xDEu;
        buf[len++] = 0xADu;
        buf[len++] = 0xBEu;
        memcpy(buf + len, valid_pkt, valid_len);
        len += valid_len;
        for (size_t i = 0u; i < 17u; ++i) {
            buf[len++] = 0x5Au;
        }

        asi_real_dchid_rx_t rx;
        asi_real_dchid_pkt_t pkt;
        size_t consumed = 0u;
        memset(&rx, 0, sizeof(rx));
        asi_real_dchid_rx_reset(&rx);

        CHECK(asi_real_dchid_rx_feed(&rx, buf, len, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(consumed == len);
        CHECK(rx.checksum_errors == 1u);
        CHECK(pkt.channel == ASI_REAL_DCHID_CH_REPORT && pkt.seq == 11u &&
              pkt.iface == ASI_REAL_DCHID_IF_KBD &&
              pkt.payload[1] == ASI_HID_MOD_LCTRL && pkt.payload[3] == ASI_HID_KEY_ENTER);
    }

    /* 4. CRC rescan preserves PARTIAL valid packet tail across chunk boundary */
    {
        uint8_t buf[256];
        size_t len = 0u;
        uint8_t kbd_pay[10] = { ASI_KBD_REPORT_ID, 0, 0, ASI_HID_KEY_SPACE, 0, 0, 0, 0, 0, 0 };
        uint8_t valid_pkt[64];
        size_t valid_len = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 22u, ASI_REAL_DCHID_IF_KBD,
                                                     0u, 0u, kbd_pay, (uint16_t)sizeof(kbd_pay),
                                                     valid_pkt, sizeof(valid_pkt));
        CHECK(valid_len == 32u);

        /* False-positive outer header claiming pkt_len=24 (body_need=28) swallows 12 noise bytes
         * + FIRST 16 bytes of valid_pkt; remaining 16 bytes arrive in the next chunk! */
        buf[len++] = 8u;
        buf[len++] = ASI_REAL_DCHID_CH_REPORT;
        buf[len++] = 24u;
        buf[len++] = 0u;
        buf[len++] = 1u;
        buf[len++] = ASI_REAL_DCHID_IF_MT;
        buf[len++] = 0u;
        buf[len++] = 0u;
        for (size_t i = 0u; i < 12u; ++i) {
            buf[len++] = 0xEEu;
        }
        memcpy(buf + len, valid_pkt, valid_len);
        len += valid_len;

        size_t chunk1_len = 8u + 28u; /* Ends right at false-positive body boundary (16B into valid_pkt) */
        asi_real_dchid_rx_t rx;
        asi_real_dchid_pkt_t pkt;
        size_t consumed = 0u;
        memset(&rx, 0, sizeof(rx));
        asi_real_dchid_rx_reset(&rx);

        CHECK(asi_real_dchid_rx_feed(&rx, buf, chunk1_len, &consumed, &pkt) == ASI_ERR_CRC);
        CHECK(consumed == chunk1_len && rx.checksum_errors == 1u);

        /* Feed remaining 16 bytes -> immediately completes the embedded valid packet! */
        CHECK(asi_real_dchid_rx_feed(&rx, buf + chunk1_len, len - chunk1_len, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(consumed == (len - chunk1_len));
        CHECK(pkt.seq == 22u && pkt.iface == ASI_REAL_DCHID_IF_KBD &&
              pkt.payload[3] == ASI_HID_KEY_SPACE);
    }

    /* 5. CRC rescan recovers TWO back-to-back valid packets swallowed by one false header */
    {
        uint8_t buf[256];
        size_t len = 0u;
        uint8_t p1_pay[10] = { ASI_KBD_REPORT_ID, 0, 0, ASI_HID_KEY_A, 0, 0, 0, 0, 0, 0 };
        uint8_t p2_pay[10] = { ASI_KBD_REPORT_ID, 0, 0, ASI_HID_KEY_ENTER, 0, 0, 0, 0, 0, 0 };
        uint8_t vp1[64], vp2[64];
        size_t vp1_len = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 31u, ASI_REAL_DCHID_IF_KBD,
                                                   0u, 0u, p1_pay, (uint16_t)sizeof(p1_pay), vp1, sizeof(vp1));
        size_t vp2_len = build_real_dchid_wire_pkt(ASI_REAL_DCHID_CH_REPORT, 32u, ASI_REAL_DCHID_IF_KBD,
                                                   0u, 0u, p2_pay, (uint16_t)sizeof(p2_pay), vp2, sizeof(vp2));
        CHECK(vp1_len == 32u && vp2_len == 32u);

        /* False header claiming pkt_len=64 (body_need=68) swallows 2 noise bytes + vp1(32) + vp2(32) + 2 noise */
        buf[len++] = 8u;
        buf[len++] = ASI_REAL_DCHID_CH_REPORT;
        buf[len++] = 64u;
        buf[len++] = 0u;
        buf[len++] = 0u;
        buf[len++] = ASI_REAL_DCHID_IF_MT;
        buf[len++] = 0u;
        buf[len++] = 0u;
        buf[len++] = 0xAAu;
        buf[len++] = 0xBBu;
        memcpy(buf + len, vp1, vp1_len); len += vp1_len;
        memcpy(buf + len, vp2, vp2_len); len += vp2_len;
        buf[len++] = 0xCCu;
        buf[len++] = 0xDDu;

        asi_real_dchid_rx_t rx;
        asi_real_dchid_pkt_t pkt;
        size_t consumed = 0u;
        memset(&rx, 0, sizeof(rx));
        asi_real_dchid_rx_reset(&rx);

        CHECK(asi_real_dchid_rx_feed(&rx, buf, len, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(consumed == len && rx.checksum_errors == 1u);
        CHECK(pkt.seq == 31u && pkt.payload[3] == ASI_HID_KEY_A);

        /* Drain second replayed packet cleanly */
        CHECK(asi_real_dchid_rx_feed(&rx, NULL, 0u, &consumed, &pkt) == ASI_COMPLETE);
        CHECK(consumed == 0u && pkt.seq == 32u && pkt.payload[3] == ASI_HID_KEY_ENTER);
    }
}

/* ==========================================================================
 * Test 37: Shift+F3/Shift+F4 Passthrough & Actuator Default auto_feedback=false
 * ========================================================================== */

static void test_shift_f3_f4_passthrough_and_actuator_default_off(void)
{
    /* 1. Force Touch actuator defaults auto_feedback=false so light touches emit 0 TX */
    asi_actuator_state_t act;
    asi_actuator_cmd_t cmd;
    asi_actuator_init(&act);
    CHECK(act.enabled && !act.auto_feedback);
    CHECK(!asi_actuator_eval_pressure(&act, 500u, true, 100u, &cmd));

    /* 2. FnMode=1: Shift+F3 and Shift+F4 pass through raw (no Win+Tab / Win+S hijack) */
    asi_kbd_state_t kbd;
    uint8_t krep[ASI_KBD_HID_REPORT_SIZE];
    const uint8_t empty[10]    = { 0x01u, 0, 0, 0, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t lsh_f3[10]   = { 0x01u, ASI_HID_MOD_LSHIFT, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t rsh_f4[10]   = { 0x01u, ASI_HID_MOD_RSHIFT, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t bare_f3[10]  = { 0x01u, 0, 0, ASI_HID_KEY_F3, 0, 0, 0, 0, 0, 0x00u };
    const uint8_t bare_f4[10]  = { 0x01u, 0, 0, ASI_HID_KEY_F4, 0, 0, 0, 0, 0, 0x00u };

    asi_kbd_state_init(&kbd);
    CHECK(asi_kbd_get_fn_mode(&kbd) == ASI_FN_MODE_MAC_MEDIA);

    CHECK(asi_hid_kbd_translate(&kbd, lsh_f3, sizeof(lsh_f3), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_LSHIFT && krep[3] == ASI_HID_KEY_F3);
    /* Releasing Shift before F3 keeps raw F3 latched (no spurious Win+Tab) */
    CHECK(asi_hid_kbd_translate(&kbd, bare_f3, sizeof(bare_f3), krep) == ASI_OK);
    CHECK(krep[1] == 0u && krep[3] == ASI_HID_KEY_F3);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    CHECK(asi_hid_kbd_translate(&kbd, rsh_f4, sizeof(rsh_f4), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_RSHIFT && krep[3] == ASI_HID_KEY_F4);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    /* Bare F3 / F4 still map to Win+Tab / Win+S */
    CHECK(asi_hid_kbd_translate(&kbd, bare_f3, sizeof(bare_f3), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_TAB);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);

    CHECK(asi_hid_kbd_translate(&kbd, bare_f4, sizeof(bare_f4), krep) == ASI_OK);
    CHECK(krep[1] == ASI_HID_MOD_LGUI && krep[3] == ASI_HID_KEY_S);
    CHECK(asi_hid_kbd_translate(&kbd, empty, sizeof(empty), krep) == ASI_OK);
}

int main(void)
{
    printf("=== AppleInput Multi-Transport Tier 1 Host Unit Tests ===\n");
    RUN_TEST(test_spi_crc16_and_packet_codec);
    RUN_TEST(test_spi_reassembly_and_vtable);
    RUN_TEST(test_dockchannel_mmio_and_rtkit);
    RUN_TEST(test_dockchannel_multipacket_demux);
    RUN_TEST(test_keyboard_hid_translation);
    RUN_TEST(test_ptp_5finger_multitouch_and_features);
    RUN_TEST(test_e2e_dockchannel_hid_ptp_pipeline);
    RUN_TEST(test_mtp_combo_hid_descriptor_validation);
    RUN_TEST(test_keyboard_fn_consumer_and_leds);
    RUN_TEST(test_mtp75_ballistics_and_subpixel);
    RUN_TEST(test_mtp75_two_finger_scroll);
    RUN_TEST(test_mtp75_multifinger_clicks);
    RUN_TEST(test_mtp75_tap_to_click_and_palm_rejection);
    RUN_TEST(test_keyboard_fn_release_order_and_rollover);
    RUN_TEST(test_mtp75_fuzz_wraparound_and_palm_edge_cases);
    RUN_TEST(test_dockchannel_stuck_fifo_bounded_and_spi_negative);
    RUN_TEST(test_sleep_teardown_release_contract);
    RUN_TEST(test_s0ix_vhf_lifecycle_sleep_wake_contract);
    RUN_TEST(test_sensor_hid_descriptors_validation);
    RUN_TEST(test_sensor_feature_input_and_sensitivity);
    RUN_TEST(test_j413_trackpad_dims_and_dock_led_packet);
    RUN_TEST(test_mtp75_to_5finger_ptp_translation_and_kbd_backlight);
    RUN_TEST(test_ptp_j413_upward_reswipe_lift_scantime_and_descriptor);
    RUN_TEST(test_real_dockchannel_streaming_rx_d9_query_and_zero_stall);
    RUN_TEST(test_caps_lock_led_descriptor_wire_tx_ack_and_failsafe);
    RUN_TEST(test_block2_fn_mode_mac_media_and_standard_hotkeys);
    RUN_TEST(test_block2_fn_esc_live_toggle_and_persistence_contract);
    RUN_TEST(test_block2_globe_standalone_tap_chord_suppression_and_caps_led_regression);
    RUN_TEST(test_m4_soc_board_profiles_bars_and_offsets);
    RUN_TEST(test_actuator_haptic_mtp_tx_features_and_pressure);
    RUN_TEST(test_motion_sensors_and_telemetry_arbitration);
    RUN_TEST(test_smbios_profile_deferred_d9_and_anti_wall_auto_expand);
    RUN_TEST(test_cmd_mod_chord_guard_and_kbd_backlight_hold_repeat);
    RUN_TEST(test_ptp_5finger_freed_contact_id_promotion);
    RUN_TEST(test_bottom_origin_corner_right_click_mac16_13);
    RUN_TEST(test_dockchannel_crc_rescan_hdr67_and_mmio_offsets);
    RUN_TEST(test_shift_f3_f4_passthrough_and_actuator_default_off);

    printf("\nSummary: %d/%d test suites passed.\n",
           g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}

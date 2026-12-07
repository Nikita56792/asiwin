/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Transport A — Apple SPI-HID (spi3) Protocol & Framing Core
 *
 * Supports M1/M2 MacBooks (ACPI\APPL0001). Distilled from windows-on-m1 with
 * clean CRC16-CCITT & Apple SPI-HID CRC16-USB validation, packet framing,
 * multi-packet reassembly, status ACK verification, and sub-device routing.
 */

#ifndef ASI_SPI_HID_H_
#define ASI_SPI_HID_H_

#include "asi_input_transport.h"

#define ASI_SPI_PACKET_SIZE        256u
#define ASI_SPI_HEADER_SIZE          8u
#define ASI_SPI_CRC_SIZE             2u
#define ASI_SPI_PACKET_DATA_SIZE   246u
#define ASI_SPI_WRITE_STATUS_SIZE    4u

#define ASI_SPI_PKT_READ          0x20u
#define ASI_SPI_PKT_WRITE         0x40u

/* Apple SPI-HID wire device identifiers */
#define ASI_SPI_DEV_MGMT          0x00u
#define ASI_SPI_DEV_KEYBOARD      0x01u
#define ASI_SPI_DEV_TRACKPAD      0x02u

/* Apple SPI-HID inner message types */
#define ASI_SPI_MSG_TYPE_HID_IN   0x10u
#define ASI_SPI_MSG_TYPE_GET_FEAT 0x32u
#define ASI_SPI_MSG_TYPE_SET_FEAT 0x52u

/* CRC16 algorithm selection */
typedef enum {
    ASI_SPI_CRC_CCITT = 0, /* CRC-16/CCITT-FALSE (poly 0x1021, seed 0xFFFF) */
    ASI_SPI_CRC_USB   = 1  /* Apple M1 SPI-HID wire CRC-16 (poly 0xA001, seed 0) */
} asi_spi_crc_mode_t;

/* Decoded outer 256-byte SPI packet view */
typedef struct {
    uint8_t        flags;
    uint8_t        device;
    uint16_t       offset;
    uint16_t       remaining;
    uint16_t       length;
    const uint8_t *data;
} asi_spi_packet_view_t;

/* Decoded inner protocol message view */
typedef struct {
    uint8_t        type;
    uint8_t        report;
    uint8_t        device;
    uint8_t        id;
    uint16_t       response_length;
    uint16_t       payload_length;
    const uint8_t *payload;
} asi_spi_proto_msg_t;

/* Reassembled multi-packet wire message */
typedef struct {
    uint8_t        flags;
    uint8_t        device;
    const uint8_t *data;
    size_t         length;
} asi_spi_message_view_t;

/* Multi-packet reassembly state */
typedef struct {
    bool    active;
    uint8_t flags;
    uint8_t device;
    size_t  used;
    size_t  total;
    uint8_t data[ASI_MAX_PAYLOAD_SIZE];
} asi_spi_reassembler_t;

/* Low-level SPI bus & IRQ callbacks provided by KMDF or host test harness */
typedef struct {
    asi_status_t (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    bool         (*irq_asserted)(void *ctx);
    void         (*irq_ack)(void *ctx);
    void         (*cs_reset)(void *ctx);
    void          *ctx;
} asi_spi_bus_ops_t;

/* SPI-HID transport instance */
typedef struct {
    asi_spi_bus_ops_t     bus;
    asi_spi_crc_mode_t    crc_mode;
    asi_spi_reassembler_t reassembler;
    uint8_t               tx_seq;
    bool                  initialized;
    uint32_t              rx_packets;
    uint32_t              tx_packets;
    uint32_t              crc_errors;
} asi_spi_hid_t;

/* CRC16 primitives */
uint16_t asi_crc16_ccitt(uint16_t seed, const void *data, size_t size);
uint16_t asi_crc16_usb(uint16_t seed, const void *data, size_t size);
uint16_t asi_spi_crc16(asi_spi_crc_mode_t mode, const void *data, size_t size);

/* Write status ACK verification ({0xac, 0x27, 0x68, 0xd5}) */
bool asi_spi_write_status_valid(const uint8_t *status, size_t size);

/* Outer packet encode / decode */
asi_status_t asi_spi_packet_encode(asi_spi_crc_mode_t mode,
                                   uint8_t flags, uint8_t device,
                                   uint16_t offset, uint16_t remaining,
                                   const uint8_t *data, uint16_t length,
                                   uint8_t raw[ASI_SPI_PACKET_SIZE]);

asi_status_t asi_spi_packet_decode(asi_spi_crc_mode_t mode,
                                   const uint8_t raw[ASI_SPI_PACKET_SIZE],
                                   asi_spi_packet_view_t *out);

/* Inner protocol message encode / decode */
asi_status_t asi_spi_message_encode(asi_spi_crc_mode_t mode,
                                    uint8_t type, uint8_t report,
                                    uint8_t device, uint8_t id,
                                    uint16_t response_length,
                                    const uint8_t *payload,
                                    uint16_t payload_length,
                                    uint8_t *out_buf, size_t out_cap,
                                    size_t *out_len);

asi_status_t asi_spi_message_decode(asi_spi_crc_mode_t mode,
                                    const uint8_t *raw, size_t size,
                                    asi_spi_proto_msg_t *out);

/* Multi-packet reassembly */
void asi_spi_reassembler_reset(asi_spi_reassembler_t *state);
asi_status_t asi_spi_reassembler_push(asi_spi_reassembler_t *state,
                                      const asi_spi_packet_view_t *packet,
                                      asi_spi_message_view_t *out_msg);

/* Sub-device mapping helpers */
asi_subdev_t asi_spi_device_to_subdev(uint8_t spi_dev);
uint8_t asi_spi_subdev_to_device(asi_subdev_t subdev);

/* Trackpad dimensions & multitouch enable packet builders (from windows-on-m1) */
asi_status_t asi_spi_encode_trackpad_dim_req(asi_spi_crc_mode_t mode,
                                             uint8_t msg_id,
                                             uint8_t raw[ASI_SPI_PACKET_SIZE]);
asi_status_t asi_spi_encode_trackpad_mt_enable(asi_spi_crc_mode_t mode,
                                               uint8_t msg_id,
                                               uint8_t raw[ASI_SPI_PACKET_SIZE]);

/* Bind an asi_spi_hid_t instance to the unified transport vtable */
asi_status_t asi_spi_hid_transport_bind(asi_spi_hid_t *ctx,
                                        const asi_spi_bus_ops_t *bus_ops,
                                        asi_spi_crc_mode_t crc_mode,
                                        asi_transport_t *out_transport);

#endif /* ASI_SPI_HID_H_ */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Multi-Transport Input Core — Unified Transport Abstraction
 *
 * Freestanding C11 header separating hardware transports (M1/M2 SPI-HID and
 * M2 Pro/Max, M3, M4 Max DockChannel MTP + RTKit) from shared HID / Keyboard /
 * Windows Precision Touchpad (PTP) synthesis.
 */

#ifndef ASI_INPUT_TRANSPORT_H_
#define ASI_INPUT_TRANSPORT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Maximum reassembled transport payload bytes (covers descriptors & MT frames) */
#define ASI_MAX_PAYLOAD_SIZE    2048u

/* Unified status codes across transports, protocol framing, and HID/PTP core */
typedef enum {
    ASI_OK          =  0,
    ASI_COMPLETE    =  1,
    ASI_ERR_ARG     = -1,
    ASI_ERR_CRC     = -2,
    ASI_ERR_LENGTH  = -3,
    ASI_ERR_SEQ     = -4,
    ASI_ERR_TIMEOUT = -5,
    ASI_ERR_PROTO   = -6,
    ASI_ERR_FULL    = -7,
    ASI_ERR_EMPTY   = -8,
    ASI_ERR_STATE   = -9,
    ASI_ERR_NO_HW   = -10
} asi_status_t;

/* Supported hardware transport families */
typedef enum {
    ASI_TRANSPORT_NONE            = 0,
    ASI_TRANSPORT_SPI_HID         = 1, /* ACPI\APPL0001 — M1/M2 spi3 */
    ASI_TRANSPORT_DOCKCHANNEL_MTP = 2  /* ACPI\APPL0004 — M2P/M3/M4 Max T6041 */
} asi_transport_kind_t;

/* Normalized Apple input sub-devices across both SPI-HID and DockChannel MTP */
typedef enum {
    ASI_SUBDEV_MGMT     = 0,
    ASI_SUBDEV_KEYBOARD = 1,
    ASI_SUBDEV_TRACKPAD = 2,
    ASI_SUBDEV_STM      = 3,
    ASI_SUBDEV_ACTUATOR = 4,
    ASI_SUBDEV_ACCEL    = 5,
    ASI_SUBDEV_UNKNOWN  = 0xFF
} asi_subdev_t;

/* Normalized message types delivered by transport poll_rx() */
typedef enum {
    ASI_MSG_INPUT_REPORT   = 0x01,
    ASI_MSG_OUTPUT_REPORT  = 0x02,
    ASI_MSG_FEATURE_RESP   = 0x03,
    ASI_MSG_DESCRIPTOR     = 0x04,
    ASI_MSG_MGMT           = 0x05,
    ASI_MSG_BOOT_MARKER    = 0x06
} asi_msg_type_t;

/* Portable MMIO callback table (real MmMapIoSpace in KMDF, virtual in tests) */
typedef struct {
    uint32_t (*read32)(void *ctx, uint64_t addr);
    void     (*write32)(void *ctx, uint64_t addr, uint32_t val);
    uint64_t (*read64)(void *ctx, uint64_t addr);
    void     (*write64)(void *ctx, uint64_t addr, uint64_t val);
    void      *ctx;
} asi_mmio_ops_t;

/* Transport-agnostic received event passed up to the HID/PTP layer */
typedef struct {
    asi_subdev_t subdev;
    uint8_t      msg_type;
    uint8_t      report_id;
    uint8_t      flags;
    uint16_t     length;
    uint8_t      payload[ASI_MAX_PAYLOAD_SIZE];
} asi_rx_event_t;

/* Unified hardware transport vtable */
typedef struct {
    asi_status_t (*init)(void *impl);
    asi_status_t (*poll_rx)(void *impl, asi_rx_event_t *out_event);
    asi_status_t (*send_tx)(void *impl, asi_subdev_t subdev, uint8_t msg_type,
                            const uint8_t *data, size_t len);
    asi_status_t (*ack_irq)(void *impl, uint32_t *out_irq_status);
    asi_status_t (*reset)(void *impl);
} asi_transport_ops_t;

/* Bound transport instance (kind + ops vtable + implementation state pointer) */
typedef struct {
    asi_transport_kind_t       kind;
    const asi_transport_ops_t *ops;
    void                      *impl;
} asi_transport_t;

/* Supported Apple Silicon SoC families for DockChannel MTP & trackpad profiles */
typedef enum {
    ASI_INPUT_SOC_UNKNOWN = 0,
    ASI_INPUT_SOC_T8112   = 0x8112u,
    ASI_INPUT_SOC_T8132   = 0x8132u,
    ASI_INPUT_SOC_T6040   = 0x6040u,
    ASI_INPUT_SOC_T6041   = 0x6041u
} asi_input_soc_id_t;

/* Per-SoC / per-board DockChannel MTP & trackpad dimension descriptor */
typedef struct {
    asi_input_soc_id_t soc_id;
    const char        *soc_name;
    const char        *board_id;
    const char        *model_id;
    uint64_t           dc_irq_base;
    uint64_t           dc_cfg_base;
    uint64_t           dc_data_base;
    uint64_t           asc_base;
    uint64_t           asc_mbox_offset;
    uint32_t           dc_irq;
    uint32_t           tp_width_hmm;
    uint32_t           tp_height_hmm;
    int32_t            tp_min_x;
    int32_t            tp_max_x;
    int32_t            tp_min_y;
    int32_t            tp_max_y;
} asi_input_board_profile_t;

/* ==========================================================================
 * Freestanding Memory & Endianness Helpers (no libc dependency)
 * ========================================================================== */

static inline void asi_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    while (len--) {
        *p++ = 0u;
    }
}

static inline void asi_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (len--) {
        *d++ = *s++;
    }
}

static inline int asi_memcmp(const void *a, const void *b, size_t len)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (len--) {
        if (*pa != *pb) {
            return (int)*pa - (int)*pb;
        }
        pa++;
        pb++;
    }
    return 0;
}

static inline uint16_t asi_get_le16(const uint8_t *b)
{
    return (uint16_t)b[0] | (uint16_t)((uint16_t)b[1] << 8);
}

static inline void asi_put_le16(uint8_t *b, uint16_t v)
{
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline uint32_t asi_get_le32(const uint8_t *b)
{
    return (uint32_t)b[0]
         | ((uint32_t)b[1] << 8)
         | ((uint32_t)b[2] << 16)
         | ((uint32_t)b[3] << 24);
}

static inline void asi_put_le32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)((v >> 8) & 0xFFu);
    b[2] = (uint8_t)((v >> 16) & 0xFFu);
    b[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline int32_t asi_get_le_i16(const uint8_t *b)
{
    uint16_t u = asi_get_le16(b);
    if ((u & 0x8000u) != 0u) {
        return (int32_t)u - 0x10000;
    }
    return (int32_t)u;
}

/* Convenience vtable dispatchers */
static inline asi_status_t asi_transport_init(asi_transport_t *t)
{
    if (!t || !t->ops || !t->ops->init || !t->impl) {
        return ASI_ERR_ARG;
    }
    return t->ops->init(t->impl);
}

static inline asi_status_t asi_transport_poll_rx(asi_transport_t *t,
                                                 asi_rx_event_t *out_event)
{
    if (!t || !t->ops || !t->ops->poll_rx || !t->impl || !out_event) {
        return ASI_ERR_ARG;
    }
    return t->ops->poll_rx(t->impl, out_event);
}

static inline asi_status_t asi_transport_send_tx(asi_transport_t *t,
                                                 asi_subdev_t subdev,
                                                 uint8_t msg_type,
                                                 const uint8_t *data,
                                                 size_t len)
{
    if (!t || !t->ops || !t->ops->send_tx || !t->impl) {
        return ASI_ERR_ARG;
    }
    return t->ops->send_tx(t->impl, subdev, msg_type, data, len);
}

static inline asi_status_t asi_transport_ack_irq(asi_transport_t *t,
                                                 uint32_t *out_irq_status)
{
    if (!t || !t->ops || !t->ops->ack_irq || !t->impl) {
        return ASI_ERR_ARG;
    }
    return t->ops->ack_irq(t->impl, out_irq_status);
}

static inline asi_status_t asi_transport_reset(asi_transport_t *t)
{
    if (!t || !t->ops || !t->ops->reset || !t->impl) {
        return ASI_ERR_ARG;
    }
    return t->ops->reset(t->impl);
}

#endif /* ASI_INPUT_TRANSPORT_H_ */

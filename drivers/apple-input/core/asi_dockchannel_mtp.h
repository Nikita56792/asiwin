/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Transport B — Apple DockChannel MTP (dockchannel,t8002 + iop,ascwrap-v6 RTKit)
 *
 * Targets Apple M2 Pro/Max, M3, and M4 Max (T6041 / Mac16,5, ACPI\APPL0004).
 * Implements:
 *   1. DockChannel (t8002) FIFO ring MMIO engine (RX_COUNT, RX_DATA, TX_FREE,
 *      TX_DATA, IRQ mask/ack at 0x514B14000 / 0x514B30000 / 0x514B34000).
 *   2. RTKit MTP ASC (iop,ascwrap-v6 @ 0x514600000) endpoint bring-up state
 *      machine (IOP wake, HELLO/HELLO_ACK, EPMAP discovery, START_EP, PWR ON).
 *   3. DockChannel-HID packet framing with IEEE CRC-32 verification, streaming
 *      multi-packet RX reassembly, and SUBDEV_KEYBOARD / SUBDEV_TRACKPAD /
 *      SUBDEV_STM demultiplexing.
 */

#ifndef ASI_DOCKCHANNEL_MTP_H_
#define ASI_DOCKCHANNEL_MTP_H_

#include "asi_input_transport.h"

/* ==========================================================================
 * Apple T6041 (M4 Max / Mac16,5) Hardware Addresses & IRQs
 * (Validated against live IODT reg[1..3] & acpi/src/profiles.c)
 * ========================================================================== */
#define ASI_ASC_MBOX_OFFSET_DEFAULT    0x8000ULL

#define ASI_T6041_DC_MTP_IRQ_BASE      0x514B14000ULL /* reg[1], 0x1000 */
#define ASI_T6041_DC_MTP_CFG_BASE      0x514B30000ULL /* reg[2], 0x1000 */
#define ASI_T6041_DC_MTP_DATA_BASE     0x514B34000ULL /* reg[3], 0x1000 */
#define ASI_T6041_DC_MTP_REG_SIZE      0x1000ULL
#define ASI_T6041_DC_MTP_IRQ           776u

#define ASI_T6041_MTP_ASC_BASE         0x514600000ULL /* reg[0], 0x88000 */
#define ASI_T6041_MTP_ASC_SIZE         0x88000ULL
#define ASI_T6041_MTP_ASC_MBOX_OFFSET  ASI_ASC_MBOX_OFFSET_DEFAULT
#define ASI_T6041_MTP_IRQ_BASE         792u           /* 792..795 */

#define ASI_T6041_DART_MTP_BASE        0x514800000ULL /* reg[0], 0xC000 */
#define ASI_T6041_DART_MTP_SIZE        0xC000ULL
#define ASI_T6041_DART_MTP_IRQ         775u

/* Apple T8132 (M4 / Mac16,13) DockChannel MTP Addresses */
#define ASI_T8132_DC_MTP_IRQ_BASE      0x394B14000ULL /* reg[1], 0x1000 */
#define ASI_T8132_DC_MTP_CFG_BASE      0x394B30000ULL /* reg[2], 0x1000 */
#define ASI_T8132_DC_MTP_DATA_BASE     0x394B34000ULL /* reg[3], 0x1000 */
#define ASI_T8132_MTP_ASC_BASE         0x394600000ULL /* reg[0], 0x88000 */
#define ASI_T8132_MTP_ASC_MBOX_OFFSET  ASI_ASC_MBOX_OFFSET_DEFAULT

/* Apple T8112 (M2 / Mac14,2) DockChannel MTP Addresses & IRQs */
#define ASI_T8112_DC_MTP_IRQ_BASE      0x24EB14000ULL /* reg[1], 0x1000 */
#define ASI_T8112_DC_MTP_CFG_BASE      0x24EB30000ULL /* reg[2], 0x1000 */
#define ASI_T8112_DC_MTP_DATA_BASE     0x24EB34000ULL /* reg[3], 0x1000 */
#define ASI_T8112_DC_MTP_IRQ           850u
#define ASI_T8112_MTP_ASC_BASE         0x24E400000ULL
#define ASI_T8112_MTP_ASC_MBOX_OFFSET  ASI_ASC_MBOX_OFFSET_DEFAULT

/* ==========================================================================
 * DockChannel (t8002) MMIO Register Offsets
 * ========================================================================== */
/* IRQ aperture (irq_base, 0x514B14000 on T6041) */
#define ASI_DC_IRQ_MASK                0x0000u
#define ASI_DC_IRQ_FLAG                0x0004u
#define ASI_DC_IRQ_TX                  (1u << 0)
#define ASI_DC_IRQ_RX                  (1u << 1)

/* Config aperture (cfg_base, 0x514B30000 on T6041) */
#define ASI_DC_CFG_TX_THRESH           0x000Cu
#define ASI_DC_CFG_RX_THRESH           0x0010u

/* Data FIFO aperture (data_base, 0x514B34000 on T6041) */
#define ASI_DC_DATA_TX8                0x0004u
#define ASI_DC_DATA_TX16               0x0008u
#define ASI_DC_DATA_TX24               0x000Cu
#define ASI_DC_DATA_TX32               0x0010u
#define ASI_DC_DATA_TX_FREE            0x0014u
#define ASI_DC_DATA_RX8                0x001Cu /* (byte << 8) | valid_bit */
#define ASI_DC_DATA_RX16               0x0020u
#define ASI_DC_DATA_RX24               0x0024u
#define ASI_DC_DATA_RX32               0x0028u
#define ASI_DC_DATA_RX_COUNT           0x002Cu
#define ASI_DC_RX8_VALID_BIT           0x0001u

/* ==========================================================================
 * Apple ASC Mailbox (iop,ascwrap-v6) & RTKit Constants
 * ========================================================================== */
#define ASI_ASC_CPU_CONTROL            0x0044u
#define ASI_ASC_CPU_CONTROL_START      0x0010u

#define ASI_ASC_MBOX_A2I_CONTROL       0x0110u
#define ASI_ASC_MBOX_I2A_CONTROL       0x0114u
#define ASI_ASC_MBOX_CTRL_FULL         (1u << 16)
#define ASI_ASC_MBOX_CTRL_EMPTY        (1u << 17)
#define ASI_ASC_MBOX_A2I_SEND0         0x0800u
#define ASI_ASC_MBOX_A2I_SEND1         0x0808u
#define ASI_ASC_MBOX_I2A_RECV0         0x0830u
#define ASI_ASC_MBOX_I2A_RECV1         0x0838u

/* RTKit endpoints */
#define ASI_RTKIT_EP_MGMT              0x00u
#define ASI_RTKIT_EP_CRASHLOG          0x01u
#define ASI_RTKIT_EP_SYSLOG            0x02u
#define ASI_RTKIT_EP_DEBUG             0x03u
#define ASI_RTKIT_EP_IOREPORT          0x04u
#define ASI_RTKIT_EP_OSLOG             0x08u
#define ASI_RTKIT_EP_MTP_DEFAULT       0x20u /* First app endpoint */

/* RTKit management message types (msg0[59:52]) */
#define ASI_RTKIT_MGMT_TYPE_SHIFT      52u
#define ASI_RTKIT_MGMT_TYPE_MASK       0xFFULL
#define ASI_RTKIT_MGMT_HELLO           0x01u
#define ASI_RTKIT_MGMT_HELLO_ACK       0x02u
#define ASI_RTKIT_MGMT_START_EP        0x05u
#define ASI_RTKIT_MGMT_IOP_PWR_STATE   0x06u
#define ASI_RTKIT_MGMT_IOP_PWR_ACK     0x07u
#define ASI_RTKIT_MGMT_EPMAP           0x08u
#define ASI_RTKIT_MGMT_EPMAP_REPLY     0x08u
#define ASI_RTKIT_MGMT_AP_PWR_STATE    0x0Bu

#define ASI_RTKIT_EPMAP_DONE           (1ULL << 51)
#define ASI_RTKIT_EPMAP_REPLY_MORE     (1ULL << 0)
#define ASI_RTKIT_START_EP_FLAG        (1ULL << 1)

#define ASI_RTKIT_PWR_OFF              0x00u
#define ASI_RTKIT_PWR_QUIESCED         0x10u
#define ASI_RTKIT_PWR_ON               0x20u
#define ASI_RTKIT_PWR_INIT             0x220u

#define ASI_RTKIT_MIN_VERSION          11u
#define ASI_RTKIT_MAX_VERSION          12u

/* ==========================================================================
 * DockChannel-HID Packet Wire Format
 * ========================================================================== */
#define ASI_DCHID_MAGIC                0x4443u /* 'DC' little-endian */
#define ASI_DCHID_HDR_SIZE             16u
#define ASI_DCHID_CRC_SIZE             4u
#define ASI_DCHID_MAX_PAYLOAD          ASI_MAX_PAYLOAD_SIZE
#define ASI_DCHID_MAX_FRAME_SIZE       (ASI_DCHID_HDR_SIZE + ASI_DCHID_MAX_PAYLOAD + ASI_DCHID_CRC_SIZE)
#define ASI_DC_POLL_MAX_BYTES          (ASI_DCHID_MAX_FRAME_SIZE + 512u)
#define ASI_DC_RESET_MAX_DRAIN_BYTES   8192u

/* DockChannel sub-device IDs on the wire */
#define ASI_DCHID_SUBDEV_MGMT          0x00u
#define ASI_DCHID_SUBDEV_KEYBOARD      0x01u
#define ASI_DCHID_SUBDEV_TRACKPAD      0x02u
#define ASI_DCHID_SUBDEV_STM           0x03u
#define ASI_DCHID_SUBDEV_ACTUATOR      0x04u
#define ASI_DCHID_SUBDEV_ACCEL         0x05u

/* DockChannel packet flags */
#define ASI_DCHID_FLAG_BOOT_PROTO      (1u << 0)
#define ASI_DCHID_FLAG_ACK_REQ         (1u << 1)
#define ASI_DCHID_FLAG_MULTITOUCH      (1u << 2)

/* RTKit MTP bring-up states */
typedef enum {
    ASI_RTKIT_STATE_RESET         = 0,
    ASI_RTKIT_STATE_WAIT_HELLO    = 1,
    ASI_RTKIT_STATE_WAIT_EPMAP    = 2,
    ASI_RTKIT_STATE_START_EPS     = 3,
    ASI_RTKIT_STATE_WAIT_IOP_PWR  = 4,
    ASI_RTKIT_STATE_READY         = 5,
    ASI_RTKIT_STATE_CRASHED       = 6,
    ASI_RTKIT_STATE_ERROR         = 7
} asi_rtkit_state_t;

/* DockChannel RX stream parser state */
typedef enum {
    ASI_DC_RX_SEEK_MAGIC = 0,
    ASI_DC_RX_HDR_REST   = 1,
    ASI_DC_RX_PAYLOAD    = 2,
    ASI_DC_RX_CRC        = 3
} asi_dc_rx_phase_t;

/* Hardware MMIO configuration for DockChannel MTP + ASC */
typedef struct {
    uint64_t       irq_base;        /* 0x514B14000 on T6041 */
    uint64_t       cfg_base;        /* 0x514B30000 on T6041 */
    uint64_t       data_base;       /* 0x514B34000 on T6041 (or irq_base if flat) */
    uint64_t       asc_base;        /* 0x514600000 on T6041 (0 if RTKit unused) */
    uint64_t       asc_mbox_offset; /* 0x8000 default (iop,ascwrap-v6) */
    uint32_t       rx_threshold;    /* Default 1 byte */
    uint32_t       tx_threshold;    /* Default 4 bytes */
    uint8_t        mtp_app_ep;      /* Default 0x20 (auto-discovered if 0) */
    asi_mmio_ops_t mmio;
} asi_dockchannel_cfg_t;

/* Decoded DockChannel-HID packet header (16 bytes on wire) */
typedef struct {
    uint16_t magic;      /* ASI_DCHID_MAGIC (0x4443) */
    uint16_t hdr_len;    /* 16 */
    uint8_t  subdev;     /* ASI_DCHID_SUBDEV_* */
    uint8_t  msg_type;   /* ASI_MSG_* */
    uint8_t  report_id;
    uint8_t  flags;
    uint32_t length;     /* Payload length in bytes */
    uint32_t seq;        /* Monotonic sequence number */
} asi_dchid_hdr_t;

/* RTKit MTP endpoint state machine context */
typedef struct {
    asi_rtkit_state_t state;
    uint16_t          negotiated_ver;
    uint64_t          sys_ep_bitmap;  /* Endpoints 0..31 */
    uint64_t          app_ep_bitmap;  /* Endpoints 32..63 */
    uint8_t           mtp_ep;         /* Active MTP endpoint (e.g. 0x20) */
    uint32_t          iop_power;
    uint32_t          msgs_rx;
    uint32_t          msgs_tx;
} asi_rtkit_mtp_t;

/* DockChannel MTP transport instance */
typedef struct {
    asi_dockchannel_cfg_t cfg;
    asi_rtkit_mtp_t       rtkit;
    bool                  initialized;

    /* Streaming RX state */
    asi_dc_rx_phase_t     rx_phase;
    uint8_t               hdr_buf[ASI_DCHID_HDR_SIZE];
    size_t                hdr_pos;
    asi_dchid_hdr_t       cur_hdr;
    uint8_t               payload_buf[ASI_DCHID_MAX_PAYLOAD];
    size_t                payload_pos;
    uint8_t               crc_buf[ASI_DCHID_CRC_SIZE];
    size_t                crc_pos;
    uint8_t               tx_frame_buf[ASI_DCHID_MAX_FRAME_SIZE];

    /* TX sequence & diagnostic counters */
    uint32_t              tx_seq;
    uint32_t              rx_packets;
    uint32_t              tx_packets;
    uint32_t              crc_errors;
    uint32_t              resync_count;
} asi_dockchannel_mtp_t;

/* Standard IEEE CRC-32 (0xEDB88320) used for DockChannel-HID packet framing */
uint32_t asi_crc32_ieee(uint32_t seed, const void *data, size_t size);

/* SoC / Board Descriptor Table API (T8112, T8132, T6040, T6041) */
const asi_input_board_profile_t *asi_input_get_board_table(size_t *out_count);
const asi_input_board_profile_t *asi_input_find_board_by_id(const char *board_id);
const asi_input_board_profile_t *asi_input_resolve_board_profile(
    const char *board_id,
    const char *model_id,
    const char *soc_name,
    uint32_t    midr_part,
    uint32_t    cpu_count,
    uint64_t    mmio0_base);
const asi_input_board_profile_t *asi_input_resolve_board_profile_smbios(
    const char *system_sku,
    const char *system_sku_number,
    const char *system_version,
    const char *system_product_name,
    const char *board_override,
    const char *soc_name,
    uint32_t    midr_part,
    uint32_t    cpu_count,
    uint64_t    mmio0_base);

/* Fill DockChannel MTP config from a SoC/board profile */
void asi_dockchannel_cfg_from_profile(asi_dockchannel_cfg_t *cfg,
                                      const asi_input_board_profile_t *profile,
                                      const asi_mmio_ops_t *mmio);

/* Fill default T6041 (M4 Max / Mac16,5) DockChannel MTP hardware addresses */
void asi_dockchannel_cfg_t6041_defaults(asi_dockchannel_cfg_t *cfg,
                                        const asi_mmio_ops_t *mmio);

/* Low-level DockChannel (t8002) FIFO MMIO operations */
uint32_t asi_dc_fifo_rx_count(const asi_dockchannel_mtp_t *ctx);
uint32_t asi_dc_fifo_tx_free(const asi_dockchannel_mtp_t *ctx);
size_t   asi_dc_fifo_read(asi_dockchannel_mtp_t *ctx, uint8_t *dst, size_t max_len);
size_t   asi_dc_fifo_write(asi_dockchannel_mtp_t *ctx, const uint8_t *src, size_t len);
void     asi_dc_irq_set_mask(asi_dockchannel_mtp_t *ctx, uint32_t mask);
uint32_t asi_dc_irq_read_and_ack(asi_dockchannel_mtp_t *ctx);

/* DockChannel-HID packet framing helpers */
asi_subdev_t asi_dchid_subdev_decode(uint8_t wire_subdev);
uint8_t      asi_dchid_subdev_encode(asi_subdev_t subdev);

asi_status_t asi_dchid_packet_encode(uint8_t wire_subdev, uint8_t msg_type,
                                     uint8_t report_id, uint8_t flags,
                                     uint32_t seq,
                                     const uint8_t *payload, uint32_t payload_len,
                                     uint8_t *out_buf, size_t out_cap,
                                     size_t *out_len);

asi_status_t asi_dchid_packet_decode(const uint8_t *raw, size_t raw_len,
                                     asi_dchid_hdr_t *out_hdr,
                                     const uint8_t **out_payload);

/* RTKit MTP ASC (iop,ascwrap-v6) bring-up state machine */
asi_status_t asi_rtkit_mtp_start(asi_dockchannel_mtp_t *ctx);
asi_status_t asi_rtkit_mtp_step(asi_dockchannel_mtp_t *ctx);
bool         asi_rtkit_mtp_is_ready(const asi_dockchannel_mtp_t *ctx);

/* Bind an asi_dockchannel_mtp_t instance to the unified transport vtable */
asi_status_t asi_dockchannel_mtp_transport_bind(asi_dockchannel_mtp_t *ctx,
                                                const asi_dockchannel_cfg_t *cfg,
                                                asi_transport_t *out_transport);

/*
 * Build a 24-byte real Apple DockChannel-HID Keyboard LED Output Report packet
 * matching upstream Asahi Linux dockchannel-hid.c (dchid_set_report -> dchid_cmd):
 *   - outer hdr (8B): hdr_len=8, channel=0x11 (CMD), length=12 LE, seq, iface (2=kbd), pad=0
 *   - sub hdr   (8B): flags=0x40 ((HID_OUTPUT_REPORT=1 << 6) | REQ_SET_REPORT=0),
 *                     unk=0, length=2 LE, retcode=0
 *   - payload   (4B): [0]=Report ID 0x01, [1]=(led_mask & 0x1F) [bit 1=0x02 Caps Lock], [2..3]=0
 *   - checksum  (4B): 0xFFFFFFFF - sum(5 LE32 words) so sum(6 LE32 words) == 0xFFFFFFFF
 */
#define ASI_REAL_DCHID_LED_PKT_SIZE       24u
#define ASI_REAL_DCHID_CMD_PKT_SIZE       24u
#define ASI_REAL_DCHID_RX_BUF_SIZE        2560u
#define ASI_REAL_DCHID_CH_CMD             0x11u
#define ASI_REAL_DCHID_CH_REPORT          0x12u
#define ASI_REAL_DCHID_IF_COMM            0u
#define ASI_REAL_DCHID_IF_MT              1u
#define ASI_REAL_DCHID_IF_KBD             2u
#define ASI_REAL_DCHID_FLAGS_SET_OUTPUT   0x40u /* (HID_OUTPUT_REPORT=1 << 6) | REQ_SET_REPORT=0 */
#define ASI_REAL_DCHID_FLAGS_SET_FEATURE  0x80u /* (HID_FEATURE_REPORT=2 << 6) | REQ_SET_REPORT=0 */
#define ASI_REAL_DCHID_FLAGS_GET_FEATURE  0x81u /* (HID_FEATURE_REPORT=2 << 6) | REQ_GET_REPORT=1 */
#define ASI_REAL_DCHID_MAX_IFACES         16u

/* Real Apple M2/M3/M4 DockChannel Data FIFO MMIO register offsets
 * (verified against Asahi Linux dockchannel.c & EL2 hv_win_mtp.c) */
#define ASI_REAL_DC_DATA_TX8              0x04u
#define ASI_REAL_DC_DATA_TX16             0x08u
#define ASI_REAL_DC_DATA_TX24             0x0Cu
#define ASI_REAL_DC_DATA_TX32             0x10u
#define ASI_REAL_DC_DATA_TX_FREE          0x14u
#define ASI_REAL_DC_DATA_RX8              0x1Cu
#define ASI_REAL_DC_DATA_RX16             0x20u
#define ASI_REAL_DC_DATA_RX24             0x24u
#define ASI_REAL_DC_DATA_RX32             0x28u
#define ASI_REAL_DC_DATA_RX_COUNT         0x2Cu

asi_status_t asi_dchid_build_real_led_packet_ex(uint8_t iface_id,
                                                uint8_t seq,
                                                uint8_t led_mask,
                                                uint8_t out_pkt[ASI_REAL_DCHID_LED_PKT_SIZE]);

asi_status_t asi_dchid_build_real_led_packet(uint8_t led_mask,
                                             uint8_t out_pkt[ASI_REAL_DCHID_LED_PKT_SIZE]);

/*
 * Build a 24-byte real Apple DockChannel-HID GET_REPORT(Feature) command packet
 * (e.g., report_id=0xD9 SENSOR_DIMENSIONS_REPORT_ID on iface=1 multi-touch).
 */
asi_status_t asi_dchid_build_real_get_feature_packet(uint8_t iface_id,
                                                     uint8_t report_id,
                                                     uint8_t seq,
                                                     uint8_t out_pkt[ASI_REAL_DCHID_CMD_PKT_SIZE]);

/*
 * Non-blocking real DockChannel TX FIFO packet write helper (uses DATA_TX_FREE @ +0x14
 * and DATA_TX32 @ +0x10). Returns ASI_ERR_FULL if TX FIFO lacks room (never writes
 * partial packets, never spins or blocks).
 */
asi_status_t asi_real_dc_tx_write_packet(const asi_mmio_ops_t *mmio,
                                         uint64_t data_base,
                                         const uint8_t *pkt,
                                         size_t pkt_len);

/*
 * Detect an unready or zero-stubbed DockChannel MTP transport (e.g., MTP=0 base boot
 * where TX_FREE == 0 and RX_COUNT == 0 with zero prior RX or LED TX activity) so
 * periodic LED sync suppresses error/registry-write churn while staying ready for
 * late MTP activation.
 */
static inline bool asi_real_dc_is_unready_stub(uint32_t tx_free,
                                               uint32_t rx_count,
                                               uint32_t rx_packets,
                                               uint32_t led_tx_count)
{
    return (tx_free == 0u || tx_free == 0xFFFFFFFFu) &&
           (rx_count == 0u || rx_count == 0xFFFFFFFFu) &&
           rx_packets == 0u &&
           led_tx_count == 0u;
}

/*
 * Bounded exponential retry backoff (in ms) for DockChannel LED TX failures so a
 * saturated or stalled FIFO backs off smoothly instead of spinning at 10 Hz.
 */
static inline uint64_t asi_real_dc_led_retry_backoff_ms(uint32_t consec_errors,
                                                        uint64_t base_ms,
                                                        uint64_t max_ms)
{
    uint32_t shift;
    uint64_t backoff;

    if (base_ms == 0ULL || max_ms == 0ULL) {
        return 0ULL;
    }
    if (base_ms >= max_ms) {
        return max_ms;
    }
    shift = (consec_errors > 1u) ? (consec_errors - 1u) : 0u;
    if (shift > 10u) {
        shift = 10u;
    }
    backoff = base_ms << shift;
    return (backoff > max_ms || backoff < base_ms) ? max_ms : backoff;
}

/*
 * Non-blocking streaming real DockChannel-HID RX packet reassembler.
 * Reassembles split/partial FIFO chunks with zero busy-waiting and slides
 * byte-by-byte on corrupt headers instead of flushing in-flight packets.
 */
typedef struct {
    uint8_t  hdr[8];
    uint32_t hdr_pos;
    uint8_t  body[ASI_REAL_DCHID_RX_BUF_SIZE];
    uint32_t body_pos;
    uint32_t body_need;
    uint16_t pkt_len;
    uint8_t  channel;
    uint8_t  seq;
    uint8_t  iface;
    uint32_t resync_count;
    uint32_t checksum_errors;
    uint8_t  replay[ASI_REAL_DCHID_RX_BUF_SIZE + 8u];
    uint32_t replay_pos;
    uint32_t replay_len;
} asi_real_dchid_rx_t;

typedef struct {
    uint8_t        channel;
    uint8_t        seq;
    uint8_t        iface;
    uint8_t        sub_flags;
    uint16_t       sub_len;
    uint32_t       retcode;
    const uint8_t *payload; /* Points into rx->body + 8 until next feed call */
} asi_real_dchid_pkt_t;

/*
 * Non-blocking deferred 0xD9 factory trackpad sensor-dimension calibration
 * state machine. Safe on M4 (T8132) because the GET_REPORT(Feature, 0xD9)
 * command is transmitted ONLY after a live 0x75 multi-touch report proves
 * interface 1 is alive (mt=1, rdy=1), never while mt=1(rdy=0).
 */
#define ASI_DC_D9_DEFERRED_MAX_ATTEMPTS   4u

typedef struct {
    bool    dims_from_d9;
    bool    deferred_sent;
    uint8_t deferred_attempts;
    uint8_t tx_seq;
} asi_d9_calib_state_t;

void         asi_d9_calib_init(asi_d9_calib_state_t *st);
void         asi_d9_calib_on_d0_entry(asi_d9_calib_state_t *st);
void         asi_d9_calib_mark_applied(asi_d9_calib_state_t *st);
asi_status_t asi_d9_calib_try_send_deferred(asi_d9_calib_state_t *st,
                                            const asi_mmio_ops_t *mmio,
                                            uint64_t data_base);

bool         asi_dchid_is_real_led_ack(const asi_real_dchid_pkt_t *pkt,
                                       uint8_t kbd_iface);
void         asi_real_dchid_rx_reset(asi_real_dchid_rx_t *rx);
asi_status_t asi_real_dchid_rx_feed(asi_real_dchid_rx_t *rx,
                                    const uint8_t *src, size_t src_len,
                                    size_t *out_consumed,
                                    asi_real_dchid_pkt_t *out_pkt);

#endif /* ASI_DOCKCHANNEL_MTP_H_ */

/* SPDX-License-Identifier: MIT */
/*
 * brcm_bt_pcie.h - Broadcom BCM4378 / BCM4387 / BCM4388 Apple Silicon PCIe
 *                  Bluetooth 5.3 Converged IPC Transport (Linux hci_bcm4377.c).
 *
 * Implements the authentic Broadcom Converged IPC wire protocol:
 *   - 0x68-byte shared DMA context (brcm_bt_ipc_ctx) + ring_state head/tail arrays
 *   - BAR0 (0x0140..0x0598) & BAR2 (0x200450..0x20049C) bootstage / RTI handshake
 *   - BAR0 doorbell format: (val << 16) | (doorbell_id << 8) | BIT(5)
 *   - Control Ring (XFER 0 / COMP 0) 52-byte CREATE/DESTROY ring messages
 *   - Transfer Rings: CONTROL(0), HCI_H2D(1), HCI_D2H(2), SCO_H2D(3),
 *                     SCO_D2H(4), ACL_H2D(5), ACL_D2H(6)
 *   - Completion Rings: ACK_CONTROL(0), ACK_HCI_ACL(1), EVENT_HCI_ACL(2),
 *                       ACK_SCO(3), EVENT_SCO(4)
 *   - Real HCI state machine (HCI_Reset, Read_Local_Version, Read_BD_ADDR,
 *     Set_Event_Mask, LE scan / Classic Inquiry, and PatchRAM fallback).
 *
 * Freestanding C11 (zero libc/Windows headers).
 */

#ifndef APPLE_WLAN_BT_BRCM_BT_PCIE_H_
#define APPLE_WLAN_BT_BRCM_BT_PCIE_H_

#include "brcm_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Real Broadcom PCIe Bluetooth BAR0 Register Offsets (Linux hci_bcm4377.c)
 * Verified for Apple Silicon BCM4378 / BCM4387 (14e4:5F71) / BCM4388.
 * All live inside BAR0_WINDOW1 (0x18002000 -> BAR0 + 0x0000..0x0FFF).
 * ========================================================================== */

#define BRCM_BT_BAR0_FW_DOORBELL        0x0140U
#define BRCM_BT_BAR0_RTI_CONTROL        0x0144U
#define BRCM_BT_BAR0_SLEEP_CONTROL      0x0150U
#define BRCM_BT_BAR0_DOORBELL           0x0174U
#define BRCM_BT_BAR0_HOST_WINDOW_LO     0x0590U
#define BRCM_BT_BAR0_HOST_WINDOW_HI     0x0594U
#define BRCM_BT_BAR0_HOST_WINDOW_SZ     0x0598U

/* BAR0_DOORBELL (0x0174) bitfield layout (exact Linux hci_bcm4377.c) */
#define BRCM_BT_BAR0_DOORBELL_VALUE_SHIFT 16U
#define BRCM_BT_BAR0_DOORBELL_IDX_SHIFT   8U
#define BRCM_BT_BAR0_DOORBELL_RING        (1U << 5) /* BIT(5) = 0x20 */

/* Real Broadcom PCIe Bluetooth BAR0 OTP Offsets (exact Linux hci_bcm4377.c) */
#define BRCM_BT_OTP_OFFSET_4378         0x4120U
#define BRCM_BT_OTP_OFFSET_4387         0x413CU
#define BRCM_BT_OTP_OFFSET_4388         0x415CU
#define BRCM_BT_OTP_SIZE                0x00E0U
#define BRCM_BT_OTP_SYS_VENDOR          0x15U
#define BRCM_BT_OTP_CIS                 0x80U
#define BRCM_BT_OTP_VENDOR_HDR          0x00000008U
#define BRCM_BT_OTP_MAX_PARAM_LEN       16U

/* Real Broadcom PCIe Bluetooth BAR2 RTI / Context Registers (Linux hci_bcm4377.c)
 * NOTE: On BCM4388 (14E4:5F72), all BAR2 RTI registers are shifted by +0x200000
 * (bcm4377_hw_variants[BCM4388].bar2_offset = 0x200000); BCM4378/BCM4387 use 0. */
#define BRCM_BT_BAR2_OFFSET_4388        0x00200000U
#define BRCM_BT_BAR2_CONTEXT_ADDR_HI    0x00200450U
#define BRCM_BT_BAR2_BOOTSTAGE          0x00200454U
#define BRCM_BT_BAR2_RTI_STATUS         0x0020045CU
#define BRCM_BT_BAR2_FW_LO              0x00200478U
#define BRCM_BT_BAR2_FW_HI              0x0020047CU
#define BRCM_BT_BAR2_FW_SIZE            0x00200480U
#define BRCM_BT_BAR2_CONTEXT_ADDR_LO    0x0020048CU
#define BRCM_BT_BAR2_RTI_WINDOW_LO      0x00200494U
#define BRCM_BT_BAR2_RTI_WINDOW_HI      0x00200498U
#define BRCM_BT_BAR2_RTI_WINDOW_SIZE    0x0020049CU
#define BRCM_BT_BAR2_MIN_RTI_SIZE       0x00200500U

/* Linux hci_bcm4377.c DMA window mask written to BAR0_HOST_WINDOW_SZ (0x0598) */
#define BRCM_BT_DMA_MASK                0xFFFFFE00U

/* Default Linux hci_bcm4377.c timeouts (ms) */
#define BRCM_BT_BOOT_TIMEOUT_MS         5000U
#define BRCM_BT_RTI_TIMEOUT_MS          1000U
#define BRCM_BT_CTRL_TIMEOUT_MS         1000U

/* Completion ring intmod_delay / unk / intmod_bytes (250 us for low-latency gaming BT) */
#define BRCM_BT_COMP_INTMOD_DELAY_HCI   250U
#define BRCM_BT_COMP_INTMOD_BYTES_DEF   0xFFFFFFFFU
#define BRCM_BT_COMP_UNK_DEF            0xFFFFFFFFU

/* BAR0_SLEEP_CONTROL (0x0150) values (hci_bcm4377.c) */
#define BRCM_BT_SLEEP_UNQUIESCE         0x00000000U
#define BRCM_BT_SLEEP_AWAKE             0x00000002U
#define BRCM_BT_SLEEP_QUIESCE           0x00000003U

/* ==========================================================================
 * Broadcom Converged IPC Wire Protocol Constants (hci_bcm4377.c)
 * ========================================================================== */

#define BRCM_BT_IPC_CTX_VERSION         1U
#define BRCM_BT_IPC_CTX_SIZE            0x68U /* 104 bytes exact */
#define BRCM_BT_IPC_CAP_ENABLED         2U
#define BRCM_BT_PERIPHERAL_INFO_SIZE    0x20U

/* Offsets within ctx_dma (16 KiB aligned DART-safe DMA slab) */
#define BRCM_BT_CTX_DMA_CTX_OFF         0x0000U /* 0x68 bytes: bcm4377_context */
#define BRCM_BT_CTX_DMA_PERIPH_OFF      0x0100U /* 0x20 bytes: peripheral_info */
#define BRCM_BT_CTX_DMA_RSTATE_OFF      0x0200U /* 0x3C bytes: ring_state arrays */

/* Ring counts advertised in bcm4377_context */
#define BRCM_BT_N_COMPLETION_RINGS      6U
#define BRCM_BT_N_TRANSFER_RINGS        9U

/* Byte offsets inside ring_state block (relative to BRCM_BT_CTX_DMA_RSTATE_OFF) */
#define BRCM_BT_RSTATE_COMP_HEAD_OFF    0x00U /* uint16_t[6] = 12 bytes */
#define BRCM_BT_RSTATE_COMP_TAIL_OFF    0x0CU /* uint16_t[6] = 12 bytes */
#define BRCM_BT_RSTATE_XFER_HEAD_OFF    0x18U /* uint16_t[9] = 18 bytes */
#define BRCM_BT_RSTATE_XFER_TAIL_OFF    0x2AU /* uint16_t[9] = 18 bytes */
#define BRCM_BT_RSTATE_TOTAL_SIZE       0x3CU /* 60 bytes */

/* Transfer ring IDs (exact enum bcm4377_transfer_ring_id) */
typedef enum brcm_bt_xfer_ring_id {
    BRCM_BT_XFER_RING_CONTROL = 0,
    BRCM_BT_XFER_RING_HCI_H2D = 1,
    BRCM_BT_XFER_RING_HCI_D2H = 2,
    BRCM_BT_XFER_RING_SCO_H2D = 3,
    BRCM_BT_XFER_RING_SCO_D2H = 4,
    BRCM_BT_XFER_RING_ACL_H2D = 5,
    BRCM_BT_XFER_RING_ACL_D2H = 6,
    BRCM_BT_XFER_RING_ACTIVE_COUNT = 7
} brcm_bt_xfer_ring_id_t;

/* Completion ring IDs (exact enum bcm4377_completion_ring_id) */
typedef enum brcm_bt_comp_ring_id {
    BRCM_BT_COMP_RING_ACK_CONTROL   = 0,
    BRCM_BT_COMP_RING_ACK_HCI_ACL   = 1,
    BRCM_BT_COMP_RING_EVENT_HCI_ACL = 2,
    BRCM_BT_COMP_RING_ACK_SCO       = 3,
    BRCM_BT_COMP_RING_EVENT_SCO     = 4,
    BRCM_BT_COMP_RING_ACTIVE_COUNT  = 5
} brcm_bt_comp_ring_id_t;

/* Doorbell indices (exact enum bcm4377_doorbell) */
#define BRCM_BT_DOORBELL_CONTROL        0U
#define BRCM_BT_DOORBELL_HCI_H2D        1U
#define BRCM_BT_DOORBELL_HCI_D2H        2U
#define BRCM_BT_DOORBELL_ACL_H2D        3U
#define BRCM_BT_DOORBELL_ACL_D2H        4U
#define BRCM_BT_DOORBELL_SCO            6U
#define BRCM_BT_DOORBELL_NONE           0xFFFFU

/* Transfer / Completion ring entry wire header sizes & flags (exact hci_bcm4377.c) */
#define BRCM_BT_XFER_ENTRY_HDR_SIZE     0x10U
#define BRCM_BT_COMP_ENTRY_HDR_SIZE     0x10U
#define BRCM_BT_XFER_FLAG_MAPPED        (1U << 0) /* Payload at DMA IOVA in entry[4..11] */
#define BRCM_BT_XFER_FLAG_INLINE        (1U << 1) /* Payload inline in entry footer */
#define BRCM_BT_COMP_FLAG_MAPPED        (1U << 0) /* Payload in D2H mapped DMA buffer (BIT(0)) */
#define BRCM_BT_COMP_FLAG_INLINE        (1U << 1) /* Payload inline in completion footer (BIT(1)) */
#define BRCM_BT_MSG_ID_INLINE           0xFFFFU
#define BRCM_BT_D2H_INIT_CREDITS        0x0FU     /* Exact Linux hci_bcm4377.c initial D2H head */

/* Control ring message types & 52-byte wire size (exact hci_bcm4377.c) */
#define BRCM_BT_CONTROL_MSG_SIZE        0x34U /* 52 bytes exact (13 x 32-bit words) */
#define BRCM_BT_CTRL_MSG_CREATE_XFER    1U
#define BRCM_BT_CTRL_MSG_CREATE_COMP    2U
#define BRCM_BT_CTRL_MSG_DESTROY_XFER   3U
#define BRCM_BT_CTRL_MSG_DESTROY_COMP   4U

#define BRCM_BT_XFER_RING_FLAG_VIRTUAL  (1U << 7)
#define BRCM_BT_XFER_RING_FLAG_SYNC     (1U << 8)

/* Payload sizes (4-byte aligned, matching exact Linux hci_bcm4377.c):
 *   MAX_EVENT_PAYLOAD_SIZE = 260 + 2 = 262 -> ALIGN(262, 4) = 264 (0x108, footer=66)
 *   MAX_ACL_PAYLOAD_SIZE   = 1028 + 4 = 1032 (0x408)
 *   MAX_SCO_PAYLOAD_SIZE   = 255 + 3 = 258 -> ALIGN(258, 4) = 260 (0x104, footer=65) */
#define BRCM_BT_CTRL_PAYLOAD_SIZE       BRCM_BT_CONTROL_MSG_SIZE /* 52 bytes (footer=13) */
#define BRCM_BT_HCI_PAYLOAD_SIZE        0x0108U /* 264 bytes (footer=66) */
#define BRCM_BT_ACL_PAYLOAD_SIZE        0x0408U /* 1032 bytes */
#define BRCM_BT_SCO_PAYLOAD_SIZE        0x0104U /* 260 bytes (footer=65) */

#define BRCM_BT_CMD_MAX_PAYLOAD         264U    /* 3-byte HCI CMD hdr + 255 params (aligned 4) */
#define BRCM_BT_EVT_MAX_PAYLOAD         264U    /* 2-byte HCI EVT hdr + 255 params (aligned 4) */
#define BRCM_BT_ACL_MAX_PAYLOAD         1032U   /* 4-byte HCI ACL hdr + 1028 data (aligned 4) */
#define BRCM_BT_SCO_MAX_PAYLOAD         260U    /* 3-byte HCI SCO hdr + 255 data (aligned 4) */

/* Edge-triggered MSI pending ring bitmask (derived from ring_state DMA indices) */
#define BRCM_BT_MSI_EVT_PENDING         0x00000001U
#define BRCM_BT_MSI_ACL_RX_PENDING      0x00000002U
#define BRCM_BT_MSI_SCO_RX_PENDING      0x00000004U
#define BRCM_BT_MSI_CTRL_ACK_PENDING    0x00000008U
#define BRCM_BT_MSI_ALL                 0x0000000FU

/* ==========================================================================
 * Bluetooth HCI Packet Types & Standard/Broadcom Opcodes
 * ========================================================================== */

#define BRCM_HCI_PKT_CMD                0x01U
#define BRCM_HCI_PKT_ACL                0x02U
#define BRCM_HCI_PKT_SCO                0x03U
#define BRCM_HCI_PKT_EVT                0x04U

#define BRCM_HCI_OP_INQUIRY             0x0401U
#define BRCM_HCI_OP_INQUIRY_CANCEL      0x0402U
#define BRCM_HCI_OP_SET_EVENT_MASK      0x0C01U
#define BRCM_HCI_OP_RESET               0x0C03U
#define BRCM_HCI_OP_READ_LOCAL_VER      0x1001U
#define BRCM_HCI_OP_READ_LOCAL_CMDS     0x1002U
#define BRCM_HCI_OP_READ_BD_ADDR        0x1009U
#define BRCM_HCI_OP_LE_READ_LOCAL_FEATS 0x2003U
#define BRCM_HCI_OP_LE_SET_SCAN_PARAMS  0x200BU
#define BRCM_HCI_OP_LE_SET_SCAN_ENABLE  0x200CU
#define BRCM_HCI_OP_BCM_SET_BDADDR      0xFC01U /* Linux bcm4377_hci_set_bdaddr */
#define BRCM_HCI_OP_BCM_DOWNLOAD_MINI   0xFC2EU
#define BRCM_HCI_OP_BCM_SET_COEX        0xFC41U
#define BRCM_HCI_OP_BCM_WRITE_RAM       0xFC4CU
#define BRCM_HCI_OP_BCM_LAUNCH_RAM      0xFC4EU
#define BRCM_HCI_OP_BCM_SEND_CALIB      0xFD97U /* Linux bcm4378_send_calibration */
#define BRCM_HCI_OP_BCM_SEND_PTB_4377   0xFD98U /* Linux bcm4377_send_ptb */
#define BRCM_HCI_OP_BCM_SEND_PTB        0xFE0DU /* Linux bcm4378_send_ptb (4378/4387/4388) */

#define BRCM_BT_CAL_CHUNK_SIZE          0xE6U   /* 230 bytes per 0xFD97 command (+ 1B unk + 2B blocks_left = 233 B) */
#define BRCM_BT_CAL_CMD_UNK             0x03U
#define BRCM_BT_CAL_CMD_LEN             (3U + BRCM_BT_CAL_CHUNK_SIZE) /* 233 bytes */

#define BRCM_BT_PTB_CHUNK_SIZE          0xCFU   /* 207 bytes per 0xFE0D command (+ 2B blocks_left = 209 B) */
#define BRCM_BT_PTB_CMD_LEN             (2U + BRCM_BT_PTB_CHUNK_SIZE) /* 209 bytes */

#define BRCM_HCI_EVT_INQUIRY_COMPLETE   0x01U
#define BRCM_HCI_EVT_INQUIRY_RESULT     0x02U
#define BRCM_HCI_EVT_CONN_COMPLETE      0x03U
#define BRCM_HCI_EVT_CONN_REQUEST       0x04U
#define BRCM_HCI_EVT_DISCONN_COMPLETE   0x05U
#define BRCM_HCI_EVT_AUTH_COMPLETE      0x06U
#define BRCM_HCI_EVT_REMOTE_NAME_CMPLT  0x07U
#define BRCM_HCI_EVT_ENCRYPT_CHANGE     0x08U
#define BRCM_HCI_EVT_CMD_COMPLETE       0x0EU
#define BRCM_HCI_EVT_CMD_STATUS         0x0FU
#define BRCM_HCI_EVT_NUM_COMPLETED_PKTS 0x13U
#define BRCM_HCI_EVT_PIN_CODE_REQ       0x16U
#define BRCM_HCI_EVT_LINK_KEY_REQ       0x17U
#define BRCM_HCI_EVT_LINK_KEY_NOTIF     0x18U
#define BRCM_HCI_EVT_INQUIRY_RSSI       0x22U
#define BRCM_HCI_EVT_EXT_INQUIRY_RESULT 0x2FU
#define BRCM_HCI_EVT_IO_CAP_REQ         0x31U
#define BRCM_HCI_EVT_IO_CAP_RSP         0x32U
#define BRCM_HCI_EVT_USER_CONFIRM_REQ   0x33U
#define BRCM_HCI_EVT_USER_PASSKEY_REQ   0x34U
#define BRCM_HCI_EVT_SIMPLE_PAIR_CMPLT  0x36U
#define BRCM_HCI_EVT_LE_META            0x3EU

#define BRCM_HCI_LE_SUBEVT_CONN_COMPLETE     0x01U
#define BRCM_HCI_LE_SUBEVT_ADV_REPORT        0x02U
#define BRCM_HCI_LE_SUBEVT_ENH_CONN_COMPLETE 0x0AU
#define BRCM_HCI_LE_SUBEVT_EXT_ADV_REPORT    0x0DU

#define BRCM_BT_SCAN_MAX_DEVICES        32U
#define BRCM_BT_SCAN_NAME_MAX           32U

/* Internal software demux queue capacities for EVENT_HCI_ACL & EVENT_SCO */
#define BRCM_BT_EVT_Q_DEPTH             128U
#define BRCM_BT_ACL_Q_DEPTH             128U
#define BRCM_BT_SCO_Q_DEPTH             64U

typedef enum brcm_bt_state {
    BRCM_BT_STATE_UNINIT        = 0,
    BRCM_BT_STATE_INIT          = 1,
    BRCM_BT_STATE_RTI_BOOTED    = 2,
    BRCM_BT_STATE_RINGS_READY   = 3,
    BRCM_BT_STATE_RESET_SENT    = 4,
    BRCM_BT_STATE_MINIDRV_SENT  = 5,
    BRCM_BT_STATE_PATCHRAM_XFER = 6,
    BRCM_BT_STATE_LAUNCH_SENT   = 7,
    BRCM_BT_STATE_READY         = 8,
    BRCM_BT_STATE_ERROR         = 9
} brcm_bt_state_t;

/* Boot / RTI failure stage diagnostics (for AppleBtDiag & WinPE registry) */
typedef enum brcm_bt_fail_stage {
    BRCM_BT_FAIL_NONE            = 0,
    BRCM_BT_FAIL_LINK_DOWN       = 1,
    BRCM_BT_FAIL_BOOTSTAGE       = 2,
    BRCM_BT_FAIL_RTI_STATE1      = 3,
    BRCM_BT_FAIL_RTI_STATE2      = 4,
    BRCM_BT_FAIL_CREATE_COMP     = 5,
    BRCM_BT_FAIL_CREATE_XFER     = 6,
    BRCM_BT_FAIL_HCI_RESET       = 7
} brcm_bt_fail_stage_t;

typedef struct brcm_bt_xfer_ring {
    uint16_t       ring_id;
    uint16_t       doorbell;
    uint16_t       completion_ring_id;
    uint16_t       n_entries;
    uint16_t       payload_size;        /* Inline footer bytes (0 if mapped-only/virtual) */
    uint16_t       mapped_payload_size; /* Out-of-place DMA buffer bytes per slot */
    uint16_t       stride;              /* 0x10 + payload_size */
    uint16_t       head;                /* Host producer index */
    uint16_t       tail;                /* Cached device consumer index */
    uint16_t       flags;               /* BRCM_BT_XFER_RING_FLAG_* */
    uint8_t        generation;          /* Ring generation byte in msg_id[15:8] */
    bool           d2h_buffers_only;    /* Ring carries empty RX DMA buffers (ACL_D2H) */
    bool           is_virtual;          /* Virtual ring (no descriptor memory: HCI_D2H, SCO_D2H) */
    bool           is_sync;             /* Synchronous SCO ring (BRCM_BT_XFER_RING_FLAG_SYNC) */
    bool           created;             /* Registered with firmware via Control Ring */
    brcm_dma_buf_t dma;                 /* Descriptor array DMA buffer */
    brcm_dma_buf_t mapped_dma;          /* Per-slot payload DMA slab (if mapped) */
} brcm_bt_xfer_ring_t;

typedef struct brcm_bt_comp_ring {
    uint16_t       ring_id;
    uint16_t       n_entries;
    uint16_t       payload_size;        /* Inline footer bytes */
    uint16_t       stride;              /* 0x10 + payload_size */
    uint16_t       intmod_delay;        /* Interrupt moderation delay (1000 for HCI/ACL, 0 for SCO) */
    uint16_t       head;                /* Cached device producer index */
    uint16_t       tail;                /* Host consumer index */
    uint16_t       acked_head;          /* Last head observed by DIRQL MSI ack */
    bool           created;             /* Registered with firmware via Control Ring */
    brcm_dma_buf_t dma;                 /* Completion descriptor array DMA buffer */
} brcm_bt_comp_ring_t;

typedef struct brcm_bt_config {
    uint16_t control_depth;      /* Control ACK completion ring depth (32 in Linux) */
    uint16_t hci_depth;
    uint16_t acl_depth;
    uint16_t sco_depth;
    bool     enable_sco;
    uint16_t control_xfer_depth; /* Optional Control H2D xfer ring depth (0 -> control_depth; 128 in Linux) */
} brcm_bt_config_t;

typedef struct brcm_bt_rx_evt_slot {
    uint16_t len;
    uint8_t  data[BRCM_BT_EVT_MAX_PAYLOAD];
} brcm_bt_rx_evt_slot_t;

typedef struct brcm_bt_rx_acl_slot {
    uint16_t len;
    uint8_t  data[BRCM_BT_ACL_MAX_PAYLOAD];
} brcm_bt_rx_acl_slot_t;

typedef struct brcm_bt_rx_sco_slot {
    uint16_t len;
    uint8_t  data[BRCM_BT_SCO_MAX_PAYLOAD];
} brcm_bt_rx_sco_slot_t;

typedef struct brcm_bt_local_info {
    bool     has_local_version;
    uint8_t  hci_version;
    uint16_t hci_revision;
    uint8_t  lmp_version;
    uint16_t manufacturer;
    uint16_t lmp_subversion;
    bool     has_bd_addr;
    uint8_t  bd_addr[6];
    bool     event_mask_set;
} brcm_bt_local_info_t;

typedef struct brcm_bt_pcie {
    brcm_device_t       *dev;
    brcm_dma_buf_t       ctx_dma;       /* Holds 0x68 ctx + 0x20 periph + 0x3C ring_state */
    brcm_bt_xfer_ring_t  xfer_rings[BRCM_BT_XFER_RING_ACTIVE_COUNT];
    brcm_bt_comp_ring_t  comp_rings[BRCM_BT_COMP_RING_ACTIVE_COUNT];
    brcm_bt_state_t      state;
    bool                 sco_enabled;
    bool                 rings_ready;
    uint16_t             next_msg_id;
    uint32_t             doorbell_count;
    uint32_t             ctrl_msgs_sent;
    uint32_t             ctrl_acks_rcvd;
    uint32_t             tx_acks_rcvd;
    uint32_t             evt_drops;
    uint32_t             evt_evictions;
    uint32_t             acl_drops;
    uint32_t             sco_drops;
    uint32_t             le_coded_stripped;
    uint32_t             mws_cmd_stripped;
    uint32_t             le_ext_adv_fixups;
    uint32_t             rx_evt_inquiry_res;
    uint32_t             rx_evt_inquiry_cmplt;
    uint32_t             rx_evt_le_adv;
    uint32_t             rx_evt_le_ext_adv;
    uint32_t             rx_evt_cmd_cmplt;
    uint32_t             rx_evt_cmd_status;
    uint32_t             rx_evt_conn_cmplt;
    uint32_t             rx_evt_disconn_cmplt;
    uint32_t             rx_evt_link_key;
    uint32_t             rx_cmd_errors;
    uint32_t             evt_bad_format;
    uint32_t             acl_bad_format;
    uint32_t             comp_invalid_entries;
    uint32_t             last_evt_code;
    uint32_t             last_cmd_err;
    uint32_t             last_le_ext_adv_phys;

    /* Demultiplexed D2H RX queues fed by EVENT_HCI_ACL & EVENT_SCO */
    brcm_bt_rx_evt_slot_t evt_q[BRCM_BT_EVT_Q_DEPTH];
    uint16_t              evt_q_head;
    uint16_t              evt_q_tail;
    uint16_t              evt_q_count;

    brcm_bt_rx_acl_slot_t acl_q[BRCM_BT_ACL_Q_DEPTH];
    uint16_t              acl_q_head;
    uint16_t              acl_q_tail;
    uint16_t              acl_q_count;

    brcm_bt_rx_sco_slot_t sco_q[BRCM_BT_SCO_Q_DEPTH];
    uint16_t              sco_q_head;
    uint16_t              sco_q_tail;
    uint16_t              sco_q_count;

    /* PatchRAM (.hcd) download state machine cursor */
    const uint8_t       *hcd_data;
    size_t               hcd_len;
    size_t               hcd_offset;
    uint32_t             hcd_cmds_sent;
    uint16_t             pending_opcode;

    /* Cached local controller identity from HCI bringup */
    brcm_bt_local_info_t local_info;

    /* Apple BCM4377/4387/4388 PCIe RTI boot & hardware readback diagnostics */
    uint32_t             bar2_offset;      /* 0 for 4378/4387, 0x200000 for 4388 */
    uint32_t             init_bootstage;   /* BAR2_BOOTSTAGE observed before boot */
    uint32_t             init_rti_status;  /* BAR2_RTI_STATUS observed before boot */
    uint32_t             last_bootstage;
    uint32_t             last_rti_status;
    uint32_t             last_fail_stage;  /* brcm_bt_fail_stage_t */
    uint32_t             last_fail_ring;   /* Failing ring_id if CREATE_COMP/XFER failed */
    uint64_t             host_win_base;    /* Last programmed BAR0_HOST_WINDOW base */
    uint32_t             host_win_size;    /* Last programmed BAR0_HOST_WINDOW size */
    uint32_t             cfg_bar0_win1;    /* Hardware readback of PCI cfg 0x80 */
    uint32_t             cfg_bar0_win2;    /* Hardware readback of PCI cfg 0x70 */
    uint32_t             cfg_core2_win1;   /* Hardware readback of PCI cfg 0x74 */
    uint32_t             cfg_core2_win2;   /* Hardware readback of PCI cfg 0x78 */
    uint32_t             cfg_bar2_win;     /* Hardware readback of PCI cfg 0x84 */
    uint32_t             cfg_subsys_ctrl;  /* Hardware readback of PCI cfg 0x88 */
    uint32_t             bar0_fw_db_rb;    /* Readback of BAR0 0x0140 after boot attempt */
    uint32_t             bar0_rti_ctl_rb;  /* Readback of BAR0 0x0144 after boot attempt */
    uint32_t             bar0_sleep_rb;    /* Readback of BAR0 0x0150 after boot attempt */
    bool                 windows_reprogrammed; /* True if verify_windows repaired cfg drift */
    char                 otp_stepping[BRCM_BT_OTP_MAX_PARAM_LEN];
    char                 otp_vendor[BRCM_BT_OTP_MAX_PARAM_LEN];
    uint8_t              otp_raw[BRCM_BT_OTP_SIZE];
    bool                 otp_raw_valid;
    bool                 otp_parsed;
    bool                 rti_booted;
    bool                 initialized;
} brcm_bt_pcie_t;

typedef struct brcm_bt_scan_device {
    bool    valid;
    uint8_t bd_addr[6];
    int8_t  rssi;
    uint8_t is_le;
    uint8_t addr_type;
    uint8_t name_len;
    uint8_t name[BRCM_BT_SCAN_NAME_MAX];
} brcm_bt_scan_device_t;

typedef struct brcm_bt_scan_list {
    brcm_bt_scan_device_t devices[BRCM_BT_SCAN_MAX_DEVICES];
    uint32_t              count;
    bool                  inquiry_complete;
} brcm_bt_scan_list_t;

/* Parsed HCI Command Complete / Event summary */
typedef struct brcm_hci_event {
    uint8_t  event_code;
    uint8_t  param_len;
    uint16_t cmd_opcode;      /* Valid when event_code == 0x0E or 0x0F */
    uint8_t  status;          /* Valid when event_code == 0x0E or 0x0F */
    uint8_t  params[255];
} brcm_hci_event_t;

/* ==========================================================================
 * Broadcom Converged IPC PCIe Bluetooth API
 * ========================================================================== */

void brcm_bt_default_config(brcm_bt_config_t *cfg);

/* Allocates 16 KiB DART-aligned Converged IPC context, ring_state, and ring buffers. */
brcm_status_t brcm_bt_init(brcm_bt_pcie_t         *bt,
                           brcm_device_t          *dev,
                           brcm_dma_pool_t        *dma_pool,
                           const brcm_bt_config_t *cfg);

/* Cleanly tears down Converged IPC rings (if active), quiesces BT core, clears windows. */
brcm_status_t brcm_bt_shutdown(brcm_bt_pcie_t *bt);

/* S0ix / D3 warm-retention quiesce & resume liveness probe (falls back to cold reload if dead). */
brcm_status_t brcm_bt_suspend_retain(brcm_bt_pcie_t *bt);
brcm_status_t brcm_bt_resume_check(brcm_bt_pcie_t *bt);

/* Apple BCM4377/4387 PCIe RTI bootstage/RTI handshake (0 -> 2, RTI 0 -> 1 -> 2). */
bool brcm_bt_is_hcd_format(const uint8_t *data, size_t len);

brcm_status_t brcm_bt_rti_boot(brcm_bt_pcie_t *bt,
                               uint64_t        fw_iova,
                               size_t          fw_len,
                               uint32_t        timeout_ms,
                               uint32_t       *out_bootstage,
                               uint32_t       *out_rti_status);

/*
 * Converged IPC Core Control Ring handshake (XFER_RING_CONTROL -> ACK_CONTROL):
 * Sends CREATE_COMPLETION_RING & CREATE_XFER_RING for HCI, ACL (and optional SCO),
 * waits for each firmware ack, and pre-posts D2H RX DMA buffers on HCI_D2H & ACL_D2H.
 */
brcm_status_t brcm_bt_setup_rings(brcm_bt_pcie_t *bt, uint32_t timeout_ms);
brcm_status_t brcm_bt_teardown_rings(brcm_bt_pcie_t *bt, uint32_t timeout_ms);

/* Doorbell (BAR0 0x174), lock-free pending check, & DIRQL-safe MSI inspection. */
brcm_status_t brcm_bt_ring_doorbell(brcm_bt_pcie_t *bt, uint16_t doorbell, uint16_t val);
bool          brcm_bt_has_pending_completions(const brcm_bt_pcie_t *bt);
uint32_t      brcm_bt_msi_ack(brcm_bt_pcie_t *bt);

/* Apply Apple BCM4378/BCM4387/BCM4388 Linux hci_bcm4377.c quirks to an inbound HCI event. */
void          brcm_bt_apply_event_quirks(brcm_bt_pcie_t *bt, brcm_hci_event_t *evt);

/* Drains ACK_HCI_ACL, EVENT_HCI_ACL, ACK_SCO, EVENT_SCO into software demux queues. */
uint32_t      brcm_bt_poll_completions(brcm_bt_pcie_t *bt);

/* Raw HCI Command / Event transport over Converged IPC rings */
brcm_status_t brcm_bt_send_hci_cmd(brcm_bt_pcie_t *bt,
                                   uint16_t        opcode,
                                   const uint8_t  *params,
                                   uint8_t         param_len);

brcm_status_t brcm_bt_recv_hci_event(brcm_bt_pcie_t   *bt,
                                     brcm_hci_event_t *out_evt);
bool          brcm_bt_peek_event_len(brcm_bt_pcie_t *bt, uint16_t *out_len);
bool          brcm_bt_peek_acl_len(brcm_bt_pcie_t *bt, uint16_t *out_len);
bool          brcm_bt_peek_sco_len(brcm_bt_pcie_t *bt, uint16_t *out_len);

/* Real HCI bringup & vendor command helpers */
brcm_status_t brcm_bt_send_hci_reset(brcm_bt_pcie_t *bt);
brcm_status_t brcm_bt_send_read_local_version(brcm_bt_pcie_t *bt);
brcm_status_t brcm_bt_send_read_bd_addr(brcm_bt_pcie_t *bt);
brcm_status_t brcm_bt_send_set_bdaddr(brcm_bt_pcie_t *bt, const uint8_t bd_addr[6]);
bool          brcm_bt_is_valid_bdaddr(const brcm_bt_pcie_t *bt, const uint8_t bd_addr[6]);
bool          brcm_bt_derive_stable_bdaddr(const brcm_bt_pcie_t *bt, uint8_t out_bd_addr[6]);
brcm_status_t brcm_bt_send_set_event_mask(brcm_bt_pcie_t *bt, const uint8_t mask[8]);
brcm_status_t brcm_bt_set_coex_mode(brcm_bt_pcie_t *bt,
                                    uint8_t         coex_mode,
                                    uint8_t         priority_mask);

/* Apple BCM4378/4387/4388 Taurus RF calibration (0xFD97, 0xE6-byte chunks) & PTB (0xFE0D, 0xCF-byte chunks) */
brcm_status_t brcm_bt_send_cal_chunk(brcm_bt_pcie_t *bt,
                                     const uint8_t  *chunk,
                                     size_t          chunk_len,
                                     uint16_t        blocks_left);
brcm_status_t brcm_bt_send_ptb_chunk(brcm_bt_pcie_t *bt,
                                     const uint8_t  *chunk,
                                     size_t          chunk_len,
                                     uint16_t        blocks_left);

/* Read current BAR2 bootstage and RTI status (respects BCM4388 bar2_offset) */
brcm_status_t brcm_bt_read_boot_status(const brcm_bt_pcie_t *bt,
                                       uint32_t             *out_bootstage,
                                       uint32_t             *out_rti_status);

/* Hardware-verify all 6 BCM4378/4387/4388 PCI config window/SUBSYSTEM_CTRL regs
 * (0x80, 0x70, 0x74, 0x78, 0x84, 0x88) and reprogram if any drifted. */
brcm_status_t brcm_bt_verify_windows(brcm_bt_pcie_t *bt);

/* Exact freestanding port of Linux hci_bcm4377.c bcm4377_parse_otp() via BAR0. */
uint32_t      brcm_bt_otp_offset_for_dev(const brcm_device_t *dev);
brcm_status_t brcm_bt_parse_otp(brcm_bt_pcie_t *bt);

/* Optional HCD PatchRAM fallback over HCI Command ring (0xFC2E / 0xFC4C / 0xFC4E) */
brcm_status_t brcm_bt_patchram_begin(brcm_bt_pcie_t *bt,
                                     const uint8_t  *hcd_data,
                                     size_t          hcd_len);

/* Standard HCI BLE / Classic Inquiry discovery helpers */
brcm_status_t brcm_bt_le_scan_start(brcm_bt_pcie_t *bt);
brcm_status_t brcm_bt_le_scan_stop(brcm_bt_pcie_t *bt);
brcm_status_t brcm_bt_inquiry_start(brcm_bt_pcie_t *bt, uint8_t duration_1280ms);
brcm_status_t brcm_bt_inquiry_cancel(brcm_bt_pcie_t *bt);
bool          brcm_bt_scan_ingest_event(brcm_bt_scan_list_t    *list,
                                        const brcm_hci_event_t *evt);

/*
 * Consumes one pending HCI Event, updates local_info (version/BD_ADDR/event_mask),
 * and advances the Reset/PatchRAM state machine.
 */
brcm_status_t brcm_bt_process_event(brcm_bt_pcie_t   *bt,
                                    brcm_hci_event_t *out_evt);

/* ACL TX / RX (HCI ACL header: handle[11:0] | pb[13:12] | bc[15:14], len) */
brcm_status_t brcm_bt_acl_tx(brcm_bt_pcie_t *bt,
                             uint16_t        handle_flags,
                             const uint8_t  *payload,
                             uint16_t        payload_len);

brcm_status_t brcm_bt_acl_rx(brcm_bt_pcie_t *bt,
                             uint16_t       *out_handle_flags,
                             uint8_t        *out_payload,
                             uint16_t        out_cap,
                             uint16_t       *out_len);

/* SCO TX / RX (HCI SCO header: handle_flags(2), len(1), payload) */
brcm_status_t brcm_bt_sco_tx(brcm_bt_pcie_t *bt,
                             uint16_t        handle_flags,
                             const uint8_t  *payload,
                             uint8_t         payload_len);

brcm_status_t brcm_bt_sco_rx(brcm_bt_pcie_t *bt,
                             uint16_t       *out_handle_flags,
                             uint8_t        *out_payload,
                             uint8_t         out_cap,
                             uint8_t        *out_len);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_WLAN_BT_BRCM_BT_PCIE_H_ */

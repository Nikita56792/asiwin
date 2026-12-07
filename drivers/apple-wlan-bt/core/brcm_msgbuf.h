/* SPDX-License-Identifier: MIT */
/*
 * brcm_msgbuf.h - Broadcom FullMAC PCIe MsgBuf common ring engine, doorbell
 *                 synchronization, IOCTL request/response matching, MSI
 *                 handling, and 802.11 / Ethernet packet framing.
 *
 * Freestanding C11 (zero libc/Windows headers).
 */

#ifndef APPLE_WLAN_BT_BRCM_MSGBUF_H_
#define APPLE_WLAN_BT_BRCM_MSGBUF_H_

#include "brcm_fw_loader.h"
#include "brcm_soc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * MsgBuf Protocol Constants (Broadcom PCIe FullMAC rev 6/7)
 * ========================================================================== */

#define BRCM_MSGTYPE_GEN_STATUS         0x01U
#define BRCM_MSGTYPE_RING_STATUS        0x02U
#define BRCM_MSGTYPE_FLOW_RING_CREATE   0x03U
#define BRCM_MSGTYPE_FLOW_RING_CREATE_C 0x04U
#define BRCM_MSGTYPE_FLOW_RING_DELETE   0x05U
#define BRCM_MSGTYPE_FLOW_RING_DELETE_C 0x06U
#define BRCM_MSGTYPE_IOCTLPTR_REQ       0x09U
#define BRCM_MSGTYPE_IOCTLPTR_REQ_ACK   0x0AU
#define BRCM_MSGTYPE_IOCTLRESP_BUF_POST 0x0BU
#define BRCM_MSGTYPE_IOCTL_CMPLT        0x0CU
#define BRCM_MSGTYPE_EVENT_BUF_POST     0x0DU
#define BRCM_MSGTYPE_WL_EVENT           0x0EU
#define BRCM_MSGTYPE_TX_POST            0x0FU
#define BRCM_MSGTYPE_TX_STATUS          0x10U
#define BRCM_MSGTYPE_RXBUF_POST         0x11U
#define BRCM_MSGTYPE_RX_CMPLT           0x12U

/* Common ring indices (0..4 match exact Linux brcmfmac TCM ringmem layout; 5 = default TX ring) */
typedef enum brcm_ring_id {
    BRCM_RING_H2D_CTRL_SUBMIT   = 0,
    BRCM_RING_H2D_RXPOST        = 1,
    BRCM_RING_D2H_CTRL_COMPLETE = 2,
    BRCM_RING_D2H_TX_COMPLETE   = 3,
    BRCM_RING_D2H_RX_COMPLETE   = 4,
    BRCM_RING_H2D_TXPOST        = 5,
    BRCM_RING_COMMON_COUNT      = 6
} brcm_ring_id_t;

#define BRCM_RING_COMMON_HW_COUNT       5U

/* Fixed wire item sizes matching Broadcom PCIe MsgBuf spec (rev 7+) */
#define BRCM_RING_ITEM_H2D_CTRL         40U
#define BRCM_RING_ITEM_H2D_RXPOST       32U
#define BRCM_RING_ITEM_H2D_TXPOST       48U
#define BRCM_RING_ITEM_D2H_CTRL_CMPLT   24U
#define BRCM_RING_ITEM_D2H_TX_CMPLT     24U
#define BRCM_RING_ITEM_D2H_TX_CMPLT_V6  16U
#define BRCM_RING_ITEM_D2H_RX_CMPLT     40U
#define BRCM_RING_ITEM_D2H_RX_CMPLT_V6  32U

/* Ring memory descriptor layout in TCM (16 bytes per ring, Linux brcmfmac/pcie.c) */
#define BRCM_TCM_RINGMEM_DESC_SIZE      16U
#define BRCM_RING_MAX_ITEM_OFF          4U
#define BRCM_RING_LEN_ITEMS_OFF         6U
#define BRCM_RING_MEM_BASE_ADDR_OFF     8U

/* Scratch & RingUpd DMA buffer lengths (Linux brcmfmac/pcie.c) */
#define BRCM_DMA_D2H_SCRATCH_BUF_LEN    8U
#define BRCM_DMA_D2H_RINGUPD_BUF_LEN    1024U

/* Internal packet ID bases for IOCTL response & WL event buffers on H2D_CTRL_SUBMIT */
#define BRCM_MSGBUF_IOCTLRESP_COUNT     16U
#define BRCM_MSGBUF_EVENT_BUF_COUNT     16U
#define BRCM_MSGBUF_EVENT_BUF_BYTES     4096U
#define BRCM_MSGBUF_IOCTLRESP_PKT_BASE  0x00010000U
#define BRCM_MSGBUF_EVENT_PKT_BASE      0x00020000U

/* Broadcom escan request/parameter wire versions (upstream Linux fwil_types.h) */
#define BRCM_ESCAN_REQ_VERSION_V1       1U
#define BRCM_ESCAN_REQ_VERSION_V2       2U
#define BRCM_SCAN_PARAMS_VERSION_V2     2U
#define BRCM_SCAN_PARAMS_V2_FIXED_SIZE  72U
#define BRCM_WL_SCAN_ACTION_START       1U
#define BRCM_WL_SCAN_ACTION_CONTINUE    2U
#define BRCM_WL_SCAN_ACTION_ABORT       3U

/* Broadcom error codes returned in msgbuf_ioctl_resp_hdr.status (bcmutils.h) */
#define BRCM_BCME_BUFTOOSHORT           (-14)
#define BRCM_BCME_UNSUPPORTED           (-23)
#define BRCM_BCME_BADLEN                (-24)
#define BRCM_BCME_VERSION               (-37)

/* Broadcom WLC IOCTL command IDs */
#define BRCM_WLC_UP                     2U
#define BRCM_WLC_DOWN                   3U
#define BRCM_WLC_SET_INFRA              20U
#define BRCM_WLC_SET_AUTH               22U
#define BRCM_WLC_SET_SSID               26U
#define BRCM_WLC_DISASSOC               52U
#define BRCM_WLC_SET_WSEC               134U
#define BRCM_WLC_SET_WPA_AUTH           165U
#define BRCM_WLC_SET_SCAN_CHANNEL_TIME  185U
#define BRCM_WLC_GET_VAR                262U
#define BRCM_WLC_SET_VAR                263U

/* Broadcom WSEC / WPA_AUTH / MFP / Crypto constants */
#define BRCM_WSEC_NONE                  0x0000U
#define BRCM_WSEC_WEP                   0x0001U
#define BRCM_WSEC_TKIP                  0x0002U
#define BRCM_WSEC_AES                   0x0004U

#define BRCM_WPA_AUTH_DISABLED          0x0000U
#define BRCM_WPA_AUTH_WPA_PSK           0x0004U
#define BRCM_WPA_AUTH_WPA2_UNSPECIFIED  0x0040U
#define BRCM_WPA_AUTH_WPA2_PSK          0x0080U
#define BRCM_WPA_AUTH_SAE               0x40000U

#define BRCM_MFP_NONE                   0U
#define BRCM_MFP_CAPABLE                1U
#define BRCM_MFP_REQUIRED               2U

#define BRCM_AUTH_OPEN                  0U
#define BRCM_AUTH_SHARED                1U
#define BRCM_AUTH_SAE                   3U

#define BRCM_CRYPTO_ALGO_OFF            0U
#define BRCM_CRYPTO_ALGO_WEP1           1U
#define BRCM_CRYPTO_ALGO_TKIP           2U
#define BRCM_CRYPTO_ALGO_WEP128         3U
#define BRCM_CRYPTO_ALGO_AES_CCM        4U
#define BRCM_CRYPTO_ALGO_AES_GCM        11U
#define BRCM_CRYPTO_ALGO_AES_CCM256     12U
#define BRCM_CRYPTO_ALGO_AES_GCM256     13U
#define BRCM_CRYPTO_ALGO_BIP_CMAC_128   14U

#define BRCM_WSEC_PRIMARY_KEY           (1U << 1)
#define BRCM_WSEC_KEY_WIRE_SIZE         164U
#define BRCM_WSEC_MAX_KEY_LEN           32U

/* Broadcom extended-join & direct WLC_SET_SSID / WLC_DISASSOC wire sizes */
#define BRCM_EXT_JOIN_V0_BODY_SIZE      70U
#define BRCM_EXT_JOIN_V1_BODY_SIZE      78U
#define BRCM_JOIN_SET_SSID_V0_SIZE      48U
#define BRCM_JOIN_SET_SSID_V1_SIZE      52U
#define BRCM_SCB_VAL_WIRE_SIZE          12U
#define BRCM_WPAIE_MAX_BYTES            257U

/* Broadcom CLM / TxCap chunk size (1024-byte chunks per wl_dload_data_t) */
#define BRCM_DLOAD_CHUNK_BYTES          1024U

/* Broadcom FullMAC asynchronous event framing (EtherType 0x886C) & EAPOL (0x888E) */
#define BRCM_ETHERTYPE_BCM_EVENT        0x886CU
#define BRCM_ETHERTYPE_EAPOL            0x888EU
#define BRCM_EV_SET_SSID                0U
#define BRCM_EV_DEAUTH                  5U
#define BRCM_EV_DEAUTH_IND              6U
#define BRCM_EV_ASSOC                   7U
#define BRCM_EV_DISASSOC_IND            12U
#define BRCM_EV_LINK                    16U
#define BRCM_EV_SCAN_COMPLETE           26U
#define BRCM_EV_PSK_SUP                 46U
#define BRCM_EV_IF                      54U
#define BRCM_EV_ESCAN_RESULT            69U
#define BRCM_EV_ASSOC_REQ_IE            87U
#define BRCM_EV_ASSOC_RESP_IE           88U
/* Upstream Linux brcmfmac/wcc/core.c: BRCMF_WCC_E_LAST = 213 -> DIV_ROUND_UP(213, 8) = 27.
 * BCM4387/4388 WCC firmware enforces a minimum length check on event_msgs (>= 27 bytes). */
#define BRCM_EVENTING_MASK_LEN          27U

#define BRCM_E_STATUS_SUCCESS           0U
#define BRCM_E_STATUS_FAIL              1U
#define BRCM_E_STATUS_TIMEOUT           2U
#define BRCM_E_STATUS_NO_NETWORKS       3U
#define BRCM_E_STATUS_ABORT             4U
#define BRCM_E_STATUS_PARTIAL           8U

#define BRCM_MAX_SCAN_BSSS              64U
#define BRCM_BSS_MAX_IE_BYTES           1024U

/* Freestanding Windows WDI TLV Type IDs (verified verbatim against WDK 10.0.28000 wditypes.hpp) */
#define BRCM_WDI_TLV_HDR_SIZE                   4U
#define BRCM_WDI_TLV_BSSID                      0x0002U
#define BRCM_WDI_TLV_SSID_LIST                  0x0003U
#define BRCM_WDI_TLV_CHANNEL_LIST               0x0004U
#define BRCM_WDI_TLV_VENDOR_SPECIFIC_IE         0x0005U
#define BRCM_WDI_TLV_SCAN_MODE_PARAMETERS       0x0006U
#define BRCM_WDI_TLV_SCAN_DWELL_TIME            0x0007U
#define BRCM_WDI_TLV_BSS_ENTRY                  0x0008U
#define BRCM_WDI_TLV_PROBE_RESPONSE_FRAME       0x0009U
#define BRCM_WDI_TLV_BEACON_FRAME               0x000AU
#define BRCM_WDI_TLV_BSS_ENTRY_SIGNAL_INFO      0x000BU
#define BRCM_WDI_TLV_PHY_TYPE_LIST              0x0019U
#define BRCM_WDI_TLV_BAND_CHANNEL               0x002CU
#define BRCM_WDI_TLV_ASSOC_RESULT_PARAMETERS    0x002DU
#define BRCM_WDI_TLV_ASSOC_REQUEST_FRAME        0x002EU
#define BRCM_WDI_TLV_ASSOC_RESPONSE_FRAME       0x002FU
#define BRCM_WDI_TLV_BEACON_PROBE_RESPONSE      0x0030U
#define BRCM_WDI_TLV_CONNECT_PARAMETERS         0x0033U
#define BRCM_WDI_TLV_CONNECT_BSS_ENTRY          0x0034U
#define BRCM_WDI_TLV_ASSOCIATION_RESULT         0x0035U
#define BRCM_WDI_TLV_BSS_ENTRY_CHANNEL_INFO     0x003AU
#define BRCM_WDI_TLV_SSID                       0x003BU
#define BRCM_WDI_TLV_AUTH_ALGO_LIST             0x003CU
#define BRCM_WDI_TLV_MULTICAST_CIPHER_ALGO_LIST 0x003DU
#define BRCM_WDI_TLV_UNICAST_CIPHER_ALGO_LIST   0x003EU
#define BRCM_WDI_TLV_CONNECTION_SETTINGS        0x003FU
#define BRCM_WDI_TLV_EXTRA_ASSOC_REQ_IES        0x0040U
#define BRCM_WDI_TLV_CIPHER_KEY_TKIP_KEY        0x0049U
#define BRCM_WDI_TLV_CIPHER_KEY_TKIP_MIC        0x004AU
#define BRCM_WDI_TLV_CIPHER_KEY_TKIP_INFO       0x004BU
#define BRCM_WDI_TLV_PEER_MAC_ADDRESS           0x004CU
#define BRCM_WDI_TLV_CIPHER_KEY_ID              0x004DU
#define BRCM_WDI_TLV_CIPHER_KEY_TYPE_INFO       0x004EU
#define BRCM_WDI_TLV_CIPHER_KEY_RSC             0x004FU
#define BRCM_WDI_TLV_CIPHER_KEY_CCMP_KEY        0x0050U
#define BRCM_WDI_TLV_CIPHER_KEY_BIP_KEY         0x0051U
#define BRCM_WDI_TLV_SET_CIPHER_KEY_INFO        0x0052U
#define BRCM_WDI_TLV_DELETE_CIPHER_KEY_INFO     0x0053U
#define BRCM_WDI_TLV_LINK_STATE_CHANGE_PARAMS   0x0056U
#define BRCM_WDI_TLV_SET_RADIO_STATE            0x00A0U
#define BRCM_WDI_TLV_RADIO_STATE                0x00A1U
#define BRCM_WDI_TLV_NEED_PEER_CLEANUP          0x00B4U
#define BRCM_WDI_TLV_DISASSOC_IND_PARAMETERS    0x00BCU
#define BRCM_WDI_TLV_ALLOWED_BSSIDS_LIST        0x00C2U
#define BRCM_WDI_TLV_CIPHER_KEY_GCMP_KEY        0x012FU
#define BRCM_WDI_TLV_CIPHER_KEY_GCMP_256_KEY    0x0164U
#define BRCM_WDI_TLV_BAND_CHANNEL_LIST          0x016EU
#define BRCM_WDI_TLV_LINK_INFO                  0x0204U

/* WDI Authentication Algorithms (WDI_AUTH_ALGORITHM) */
#define BRCM_WDI_AUTH_OPEN                      1U
#define BRCM_WDI_AUTH_SHARED_KEY                2U
#define BRCM_WDI_AUTH_WPA                       3U
#define BRCM_WDI_AUTH_WPA_PSK                   4U
#define BRCM_WDI_AUTH_RSNA                      6U
#define BRCM_WDI_AUTH_RSNA_PSK                  7U
#define BRCM_WDI_AUTH_WPA3_ENT_192              8U
#define BRCM_WDI_AUTH_WPA3_SAE                  9U
#define BRCM_WDI_AUTH_OWE                       10U
#define BRCM_WDI_AUTH_WPA3_ENT                  11U

/* WDI Cipher Algorithms (WDI_CIPHER_ALGORITHM) */
#define BRCM_WDI_CIPHER_NONE                    0U
#define BRCM_WDI_CIPHER_WEP40                   1U
#define BRCM_WDI_CIPHER_TKIP                    2U
#define BRCM_WDI_CIPHER_CCMP                    4U
#define BRCM_WDI_CIPHER_WEP104                  5U
#define BRCM_WDI_CIPHER_BIP                     6U
#define BRCM_WDI_CIPHER_GCMP                    8U
#define BRCM_WDI_CIPHER_GCMP_256                9U
#define BRCM_WDI_CIPHER_CCMP_256                10U

/* WDI Cipher Key Types & Directions */
#define BRCM_WDI_KEY_TYPE_PAIRWISE              1U
#define BRCM_WDI_KEY_TYPE_GROUP                 2U
#define BRCM_WDI_KEY_TYPE_IGTK                  3U
#define BRCM_WDI_KEY_DIR_INBOUND                1U
#define BRCM_WDI_KEY_DIR_OUTBOUND               2U
#define BRCM_WDI_KEY_DIR_BOTH                   3U

/* WDI Band IDs */
#define BRCM_WDI_BAND_ID_2400                   1U
#define BRCM_WDI_BAND_ID_5000                   2U
#define BRCM_WDI_BAND_ID_6000                   6U

/* IOCTL & DMA limits */
#define BRCM_MSGBUF_MAX_IOCTL_BYTES     4096U
#define BRCM_MSGBUF_MAX_PENDING_IOCTLS  16U
#define BRCM_MSGBUF_MAX_FLOWRINGS       16U
#define BRCM_MSGBUF_FLOWRING_ID_BASE    2U
#define BRCM_MSGBUF_ETH_HDR_LEN         14U
#define BRCM_MSGBUF_DOT11_HDR_LEN       24U
#define BRCM_MSGBUF_LLC_SNAP_LEN        8U
#define BRCM_MSGBUF_TX_PREFIX_LEN       44U /* Max 802.11 Data hdr (36B) + 8B LLC/SNAP */
#define BRCM_MSGBUF_MAX_SSID_LEN        32U

/* Wi-Fi 6 / 6E bandwidth capability bitmasks (Broadcom bw_cap iovar) */
#define BRCM_BW_CAP_20MHZ               0x01U
#define BRCM_BW_CAP_40MHZ               0x02U
#define BRCM_BW_CAP_80MHZ               0x04U
#define BRCM_BW_CAP_160MHZ              0x08U
#define BRCM_BW_CAP_ALL_160MHZ          (BRCM_BW_CAP_20MHZ | BRCM_BW_CAP_40MHZ | \
                                         BRCM_BW_CAP_80MHZ | BRCM_BW_CAP_160MHZ)

/* Broadcom WLC band selectors for bw_cap */
#define BRCM_BAND_2G                    2U
#define BRCM_BAND_5G                    1U
#define BRCM_BAND_6G                    4U

/* PCIe2 MSI / Mailbox Interrupt Bits */
#define BRCM_PCIE2_MB_INT_D2H_DB        0x00000001U
#define BRCM_PCIE2_MB_INT_D2H0_DB0      0x00010000U
#define BRCM_PCIE2_MB_INT_D2H0_DB1      0x00020000U
#define BRCM_PCIE2_MB_INT_D2H1_DB0      0x00040000U
#define BRCM_PCIE2_MB_INT_D2H2_DB0      0x00100000U
#define BRCM_PCIE2_MB_INT_ALL_D2H       0x00FF0001U

/* ==========================================================================
 * Ring & MsgBuf Engine State
 * ========================================================================== */

typedef struct brcm_ring {
    brcm_ring_id_t id;
    bool           is_h2d;
    uint16_t       slot_idx;        /* Index within H2D or D2H index table */
    uint16_t       depth;           /* Number of descriptor slots */
    uint16_t       item_size;       /* Bytes per item */
    uint16_t       w_ptr;           /* Write index [0, depth) */
    uint16_t       r_ptr;           /* Read index  [0, depth) */
    uint32_t       w_idx_off;       /* BAR2 offset (TCM mode) or idxbuf offset (host mode) */
    uint32_t       r_idx_off;       /* BAR2 offset (TCM mode) or idxbuf offset (host mode) */
    brcm_dma_buf_t dma;             /* 16 KiB DART-aligned host ring memory */
} brcm_ring_t;

typedef struct brcm_pending_ioctl {
    bool     active;
    uint16_t trans_id;
    uint32_t req_id;
    uint32_t cmd;
    bool     is_set;
    char     iovar_name[24];
} brcm_pending_ioctl_t;

typedef struct brcm_ioctl_result {
    uint16_t trans_id;
    uint32_t req_id;
    int16_t  status;
    uint16_t resp_len;
    uint32_t cmd;
} brcm_ioctl_result_t;

typedef struct brcm_tx_completion {
    uint32_t pktid;
    uint16_t status;
    uint16_t flow_id;
    uint8_t  ifidx;
} brcm_tx_completion_t;

typedef struct brcm_rx_completion {
    uint32_t pktid;
    uint16_t data_len;
    uint16_t data_offset;
    uint16_t flags;
    uint8_t  ifidx;
} brcm_rx_completion_t;

typedef struct brcm_msgbuf_config {
    uint16_t h2d_ctrl_depth;
    uint16_t h2d_rxpost_depth;
    uint16_t h2d_txpost_depth;
    uint16_t d2h_ctrl_depth;
    uint16_t d2h_tx_depth;
    uint16_t d2h_rx_depth;
} brcm_msgbuf_config_t;

typedef struct brcm_flowring {
    bool           active;
    bool           created;
    bool           delete_pending;
    uint16_t       flow_id;
    uint8_t        ifidx;
    uint8_t        prio;
    uint8_t        da[6];
    uint8_t        sa[6];
    uint16_t       depth;
    uint16_t       item_size;
    uint16_t       w_ptr;
    uint16_t       r_ptr;
    uint32_t       w_idx_off;
    uint32_t       r_idx_off;
    brcm_dma_buf_t dma;
} brcm_flowring_t;

typedef struct brcm_wifi6e_caps {
    bool    enable_he;       /* Enable 802.11ax (HE) */
    uint8_t bw_cap_5g;       /* BRCM_BW_CAP_* (80/160 MHz) */
    uint8_t bw_cap_6g;       /* BRCM_BW_CAP_* (80/160 MHz on 6 GHz) */
    bool    ampdu_enable;    /* Enable A-MPDU TX/RX aggregation */
    uint8_t ampdu_ba_wsize;  /* Block-Ack window size (e.g. 64 or 256) */
    bool    amsdu_enable;    /* Enable A-MSDU inside A-MPDU */
} brcm_wifi6e_caps_t;

typedef struct brcm_msgbuf {
    brcm_device_t           *dev;
    brcm_pcie_shared_info_t  shared;
    brcm_ring_t              rings[BRCM_RING_COMMON_COUNT];
    brcm_flowring_t          flowrings[BRCM_MSGBUF_MAX_FLOWRINGS];
    brcm_dma_buf_t           idxbuf_dma;
    brcm_dma_buf_t           scratch_dma;
    brcm_dma_buf_t           ringupd_dma;
    brcm_dma_buf_t           ioctl_req_dma;
    brcm_dma_buf_t           ioctl_resp_dma;
    brcm_dma_buf_t           event_pool_dma;
    brcm_pending_ioctl_t     pending[BRCM_MSGBUF_MAX_PENDING_IOCTLS];
    uint8_t                  dma_idx_sz;     /* 0 = TCM indices, 2 = 16b host, 4 = 32b host */
    bool                     use_host_idx;
    uint32_t                 h2d_w_base_off;
    uint32_t                 h2d_r_base_off;
    uint32_t                 idx_stride;
    uint16_t                 next_trans_id;
    uint32_t                 next_req_id;
    uint32_t                 doorbell_count;
    uint32_t                 ioctl_sent_count;
    uint32_t                 ioctl_resp_count;
    uint32_t                 event_rx_count;
    uint32_t                 flowring_create_ok;
    uint32_t                 flowring_delete_ok;
    uint32_t                 last_ioctl_cmd;
    char                     last_ioctl_iovar[24];
    int32_t                  last_ioctl_status;
    uint32_t                 last_failed_ioctl_cmd;
    int32_t                  last_failed_ioctl_status;
    char                     last_failed_iovar[24];
    int32_t                  last_msgbuf_err;
    bool                     initialized;
} brcm_msgbuf_t;

/* Firmware trap auto-recovery rate limiter (prevents infinite reload loops) */
#define BRCM_FW_TRAP_RECOVERY_COOLDOWN_MS   5000U
#define BRCM_FW_TRAP_RECOVERY_WINDOW_MS     300000U
#define BRCM_FW_TRAP_RECOVERY_MAX_IN_WINDOW 5U

typedef struct brcm_fw_trap_recovery {
    uint64_t last_recovery_ms;
    uint64_t window_start_ms;
    uint32_t window_count;
    uint32_t total_traps;
    uint32_t total_recoveries;
    uint32_t throttled_count;
    bool     has_recovered;
} brcm_fw_trap_recovery_t;

typedef enum brcm_ctrl_cmplt_kind {
    BRCM_CTRL_CMPLT_NONE  = 0,
    BRCM_CTRL_CMPLT_IOCTL = 1,
    BRCM_CTRL_CMPLT_EVENT = 2
} brcm_ctrl_cmplt_kind_t;

/* 802.11 Scan & Connect Request Descriptors */
typedef struct brcm_scan_params {
    uint8_t  ssid[BRCM_MSGBUF_MAX_SSID_LEN];
    uint8_t  ssid_len;
    uint8_t  scan_type;      /* 0 = active, 1 = passive */
    uint16_t active_time_ms;
    uint16_t nchannels;
    uint16_t channels[64];
} brcm_scan_params_t;

typedef struct brcm_connect_params {
    uint8_t  ssid[BRCM_MSGBUF_MAX_SSID_LEN];
    uint8_t  ssid_len;
    uint8_t  bssid[6];
    uint16_t auth_type;          /* 0=Open, 1=WPA2-PSK, 2=WPA3-SAE */
    uint8_t  ifidx;
    bool     has_bssid;
    bool     configure_security;
    uint32_t wsec;               /* BRCM_WSEC_* bitmask */
    uint32_t wpa_auth;           /* BRCM_WPA_AUTH_* bitmask */
    uint32_t mfp;                /* BRCM_MFP_NONE / CAPABLE / REQUIRED */
    uint32_t auth_mode;          /* BRCM_AUTH_OPEN / SHARED / SAE */
    uint16_t chanspec;           /* Optional target chanspec (0 = auto) */
    uint8_t  wpaie[BRCM_WPAIE_MAX_BYTES]; /* Optional verbatim RSNE/WPA IE from WDI */
    uint16_t wpaie_len;
    uint8_t  mfp_from_rsne;      /* MFP derived directly from RSNE (0/1/2) */
    uint8_t  bip_suite[4];       /* Optional 4-byte group mgmt cipher suite (00:0F:AC:xx) */
    bool     has_bip_suite;
} brcm_connect_params_t;

typedef struct brcm_wsec_key {
    uint32_t key_index;
    uint32_t key_len;            /* 0 = delete key, 16/32 = key bytes */
    uint8_t  key_data[BRCM_WSEC_MAX_KEY_LEN];
    uint32_t algo;               /* BRCM_CRYPTO_ALGO_* */
    uint32_t flags;              /* BRCM_WSEC_PRIMARY_KEY etc. */
    uint8_t  peer_mac[6];        /* All-zero for GTK/broadcast */
    bool     is_pairwise;
    bool     is_delete;
    bool     iv_initialized;
    uint32_t rxiv_hi;
    uint16_t rxiv_lo;
} brcm_wsec_key_t;

typedef struct brcm_wl_event {
    uint32_t       event_type;   /* BRCM_EV_* */
    uint32_t       status;       /* BRCM_E_STATUS_* */
    uint32_t       reason;
    uint32_t       auth_type;
    uint32_t       datalen;
    uint8_t        addr[6];
    uint8_t        ifidx;
    uint8_t        bsscfgidx;
    const uint8_t *payload;
    size_t         payload_len;
} brcm_wl_event_t;

typedef struct brcm_bss_entry {
    bool     valid;
    uint8_t  bssid[6];
    uint8_t  ssid[BRCM_MSGBUF_MAX_SSID_LEN];
    uint8_t  ssid_len;
    uint16_t beacon_period;
    uint16_t capability;
    uint16_t chanspec;
    uint8_t  channel;
    uint8_t  band;               /* BRCM_BAND_2G / 5G / 6G */
    int16_t  rssi;
    uint16_t ie_len;
    uint8_t  ie_data[BRCM_BSS_MAX_IE_BYTES];
} brcm_bss_entry_t;

typedef struct brcm_bss_cache {
    brcm_bss_entry_t entries[BRCM_MAX_SCAN_BSSS];
    uint32_t         count;
    uint16_t         sync_id;
    bool             scan_in_progress;
    bool             scan_complete;
} brcm_bss_cache_t;

/* ==========================================================================
 * MsgBuf Engine API
 * ========================================================================== */

void brcm_msgbuf_default_config(brcm_msgbuf_config_t *cfg);

brcm_status_t brcm_msgbuf_init(brcm_msgbuf_t                 *mb,
                               brcm_device_t                 *dev,
                               const brcm_pcie_shared_info_t *shared,
                               brcm_dma_pool_t               *dma_pool,
                               const brcm_msgbuf_config_t    *cfg);

/* Cleanly mask & clear D2H mailbox interrupts and quiesce MsgBuf (D0Exit / Release) */
brcm_status_t brcm_msgbuf_quiesce(brcm_msgbuf_t *mb);

/* 64-bit FlowRing creation & teardown for high-throughput TX data paths */
brcm_status_t brcm_msgbuf_flowring_create(brcm_msgbuf_t   *mb,
                                          brcm_dma_pool_t *dma_pool,
                                          uint8_t          ifidx,
                                          const uint8_t    da[6],
                                          const uint8_t    sa[6],
                                          uint8_t          prio,
                                          uint16_t         depth,
                                          uint16_t        *out_flow_id);

brcm_status_t brcm_msgbuf_flowring_delete(brcm_msgbuf_t *mb, uint16_t flow_id);

bool brcm_msgbuf_flowring_is_created(const brcm_msgbuf_t *mb, uint16_t flow_id);
bool brcm_msgbuf_flowring_is_delete_pending(const brcm_msgbuf_t *mb, uint16_t flow_id);
void brcm_msgbuf_flowring_force_clear(brcm_msgbuf_t *mb, uint16_t flow_id);

/* Low-level ring helpers */
uint16_t      brcm_ring_used(const brcm_ring_t *ring);
uint16_t      brcm_ring_free(const brcm_ring_t *ring);
brcm_status_t brcm_ring_push(brcm_msgbuf_t *mb, brcm_ring_id_t id, const uint8_t *item);
brcm_status_t brcm_ring_pop(brcm_msgbuf_t *mb, brcm_ring_id_t id, uint8_t *out_item);

/* Doorbell & MSI handling (DIRQL-safe when BAR0 is parked on pcie2_core_base) */
brcm_status_t brcm_msgbuf_ring_doorbell(brcm_msgbuf_t *mb, uint32_t db_value);
uint32_t      brcm_msgbuf_handle_msi(brcm_msgbuf_t *mb);
uint32_t      brcm_msgbuf_isr_ack_and_mask(brcm_msgbuf_t *mb);
void          brcm_msgbuf_irq_disable(brcm_msgbuf_t *mb);
void          brcm_msgbuf_irq_enable(brcm_msgbuf_t *mb);
uint32_t      brcm_msgbuf_ack_and_rearm_msi(brcm_msgbuf_t *mb);
uint32_t      brcm_msgbuf_read_mb_int(const brcm_msgbuf_t *mb);
uint32_t      brcm_msgbuf_read_mb_mask(const brcm_msgbuf_t *mb);

/* IOCTL submission & completion matching */
brcm_status_t brcm_msgbuf_ioctl_submit(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       cmd,
                                       bool           is_set,
                                       const void    *payload,
                                       size_t         payload_len,
                                       uint16_t      *out_trans_id,
                                       uint32_t      *out_req_id);

brcm_status_t brcm_msgbuf_ioctl_poll_complete(brcm_msgbuf_t       *mb,
                                              brcm_ioctl_result_t *out_res,
                                              void                *resp_buf,
                                              size_t               resp_cap);

/* Release a timed-out pending IOCTL tracking slot so slots never leak */
void brcm_msgbuf_ioctl_cancel(brcm_msgbuf_t *mb, uint16_t trans_id);

/* Query whether an IOCTL trans_id is still awaiting completion */
bool brcm_msgbuf_ioctl_is_pending(const brcm_msgbuf_t *mb, uint16_t trans_id);

/* Read tail of Broadcom ARM firmware console ring from BAR2 TCM into NUL-terminated buffer */
size_t brcm_msgbuf_read_console(const brcm_msgbuf_t *mb, char *out_buf, size_t out_cap);

/*
 * Inspects live BAR2 TCM shared-info (flags/trap_addr/assert_line) and D2H mailbox
 * word (BRCM_D2H_DEV_FWHALT) to detect an ARM firmware trap/assert/halt. Safe against
 * 0xFFFFFFFF PCIe link-down reads and callable at DISPATCH_LEVEL/DIRQL.
 */
bool brcm_msgbuf_check_fw_trap(const brcm_msgbuf_t *mb,
                               brcm_fw_trap_info_t *out_info);

/* Freestanding trap-recovery rate-limiter (cooldown + sliding window cap) */
void brcm_fw_trap_recovery_init(brcm_fw_trap_recovery_t *rec);
bool brcm_fw_trap_recovery_allow(brcm_fw_trap_recovery_t *rec, uint64_t now_ms);

/* Read live H2D_CTRL_SUBMIT and D2H_CTRL_COMPLETE write/read ring indices for diagnostics */
void brcm_msgbuf_get_ctrl_indices(const brcm_msgbuf_t *mb,
                                  uint16_t            *out_h2d_w,
                                  uint16_t            *out_h2d_r,
                                  uint16_t            *out_d2h_w,
                                  uint16_t            *out_d2h_r);

/*
 * Polls D2H_CTRL_COMPLETE for either an IOCTL_CMPLT (0x0C) or a WL_EVENT (0x0E),
 * automatically reposting IOCTLRESP_BUF_POST / EVENT_BUF_POST buffers to H2D_CTRL_SUBMIT.
 */
brcm_status_t brcm_msgbuf_ctrl_poll(brcm_msgbuf_t          *mb,
                                    brcm_ctrl_cmplt_kind_t *out_kind,
                                    brcm_ioctl_result_t    *out_ioctl,
                                    void                   *resp_buf,
                                    size_t                  resp_cap,
                                    uint8_t                *out_event_buf,
                                    size_t                  event_cap,
                                    size_t                 *out_event_len);

/* Enables core 802.11 async WL events (escan, link, set_ssid, assoc, deauth) via event_msgs */
brcm_status_t brcm_msgbuf_enable_events(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        uint16_t      *out_trans_id);

/* Generic Broadcom IOVAR getters/setters over MsgBuf WLC_GET_VAR / WLC_SET_VAR */
brcm_status_t brcm_msgbuf_iovar_get(brcm_msgbuf_t *mb,
                                    uint8_t        ifidx,
                                    const char    *iovar_name,
                                    size_t         min_resp_bytes,
                                    uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_iovar_set(brcm_msgbuf_t *mb,
                                    uint8_t        ifidx,
                                    const char    *iovar_name,
                                    const void    *data,
                                    size_t         data_len,
                                    uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_iovar_set_u32(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        const char    *iovar_name,
                                        uint32_t       value,
                                        uint16_t      *out_trans_id);

/* Firmware join struct version negotiation ("join_ver", default v0 = 70B) */
brcm_status_t brcm_msgbuf_cmd_get_join_ver(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint16_t      *out_trans_id);

uint8_t brcm_msgbuf_parse_join_ver(int16_t        fw_status,
                                   const uint8_t *resp_buf,
                                   size_t         resp_len);

bool brcm_msgbuf_join_err_is_ver_mismatch(int16_t fw_status);

/* Ordered join attempt operation kinds (values double as ConnectJoinVer telemetry) */
typedef enum brcm_join_op_kind {
    BRCM_JOIN_OP_EXT_V1_ALLCH = 10, /* "join" v1 (78B) with chanspec = 0 (all channels) */
    BRCM_JOIN_OP_EXT_V1_CH    = 11, /* "join" v1 (78B) with explicit target chanspec */
    BRCM_JOIN_OP_SSID_V1      = 12, /* direct WLC_SET_SSID (26) v1 (52B) */
    BRCM_JOIN_OP_EXT_V0_ALLCH = 20, /* "join" v0 (70B) with chanspec = 0 (all channels) */
    BRCM_JOIN_OP_EXT_V0_CH    = 21, /* "join" v0 (70B) with explicit target chanspec */
    BRCM_JOIN_OP_SSID_V0      = 22  /* direct WLC_SET_SSID (26) v0 (48B) */
} brcm_join_op_kind_t;

size_t brcm_msgbuf_build_join_plan(uint8_t              negotiated_join_ver,
                                   bool                 has_chanspec,
                                   brcm_join_op_kind_t *out_ops,
                                   size_t               max_ops);

brcm_status_t brcm_msgbuf_cmd_join_op(brcm_msgbuf_t               *mb,
                                      const brcm_connect_params_t *params,
                                      brcm_join_op_kind_t          op_kind,
                                      uint16_t                    *out_trans_id);

/* High-level 802.11 control helpers over MsgBuf IOCTL */
brcm_status_t brcm_msgbuf_cmd_get_mac(brcm_msgbuf_t *mb,
                                      uint8_t        ifidx,
                                      uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_infra(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        bool           infra,
                                        uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_auth(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       auth_mode,
                                       uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_wsec(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       wsec,
                                       uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_wpa_auth(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint32_t       wpa_auth,
                                           uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_wpaie(brcm_msgbuf_t *mb,
                                        uint8_t        ifidx,
                                        const uint8_t *ie,
                                        size_t         ie_len,
                                        uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_wlc_up(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_wlc_down(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_bw_cap(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint32_t       band,
                                         uint32_t       bw_cap_mask,
                                         uint16_t      *out_trans_id);

/* Single-IOCTL join builders (v1 78B WCC ext-join, v0 70B ext-join, direct WLC_SET_SSID) */
brcm_status_t brcm_msgbuf_cmd_ext_join_v1(brcm_msgbuf_t               *mb,
                                          const brcm_connect_params_t *params,
                                          uint16_t                    *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_ext_join_v0(brcm_msgbuf_t               *mb,
                                          const brcm_connect_params_t *params,
                                          uint16_t                    *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_set_ssid_join(brcm_msgbuf_t               *mb,
                                            const brcm_connect_params_t *params,
                                            bool                         use_v1,
                                            uint16_t                    *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_disassoc_ex(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          const uint8_t  bssid[6],
                                          uint16_t       reason_code,
                                          uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_scan(brcm_msgbuf_t            *mb,
                                   uint8_t                   ifidx,
                                   const brcm_scan_params_t *params,
                                   uint16_t                 *out_trans_id);

brcm_status_t brcm_msgbuf_escan_start_ex(brcm_msgbuf_t            *mb,
                                         uint8_t                   ifidx,
                                         const brcm_scan_params_t *params,
                                         uint16_t                  sync_id,
                                         bool                      use_v2,
                                         uint16_t                 *out_trans_id);

brcm_status_t brcm_msgbuf_escan_start(brcm_msgbuf_t            *mb,
                                      uint8_t                   ifidx,
                                      const brcm_scan_params_t *params,
                                      uint16_t                  sync_id,
                                      uint16_t                 *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_connect(brcm_msgbuf_t               *mb,
                                      const brcm_connect_params_t *params,
                                      uint16_t                    *out_trans_id);

brcm_status_t brcm_msgbuf_set_security(brcm_msgbuf_t *mb,
                                       uint8_t        ifidx,
                                       uint32_t       wsec,
                                       uint32_t       wpa_auth,
                                       uint32_t       mfp,
                                       uint32_t       auth_mode);

brcm_status_t brcm_msgbuf_join(brcm_msgbuf_t               *mb,
                               const brcm_connect_params_t *params,
                               uint16_t                    *out_trans_id);

brcm_status_t brcm_msgbuf_cmd_disconnect(brcm_msgbuf_t *mb,
                                         uint8_t        ifidx,
                                         uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_set_wsec_key(brcm_msgbuf_t         *mb,
                                       uint8_t                ifidx,
                                       const brcm_wsec_key_t *key,
                                       uint16_t              *out_trans_id);

brcm_status_t brcm_msgbuf_delete_wsec_key(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          uint32_t       key_index,
                                          const uint8_t  peer_mac[6],
                                          uint16_t      *out_trans_id);

brcm_status_t brcm_msgbuf_set_radio_state(brcm_msgbuf_t *mb,
                                          uint8_t        ifidx,
                                          bool           radio_on,
                                          uint16_t      *out_trans_id);

/* Configure Wi-Fi 6 / 6E HE (802.11ax), 80/160 MHz bandwidth & AMPDU aggregation */
brcm_status_t brcm_msgbuf_cmd_configure_wifi6e(brcm_msgbuf_t            *mb,
                                               uint8_t                   ifidx,
                                               const brcm_wifi6e_caps_t *caps,
                                               uint32_t                 *out_cmds_submitted);

/* Download one chunk or an entire Apple CLM (.clmb) / TxCap (.txcb) blob via SET_VAR */
brcm_status_t brcm_msgbuf_cmd_download_blob_chunk(brcm_msgbuf_t          *mb,
                                                  uint8_t                 ifidx,
                                                  const brcm_blob_desc_t *desc,
                                                  size_t                  offset,
                                                  size_t                  max_chunk_bytes,
                                                  size_t                 *out_next_offset,
                                                  uint16_t               *out_trans_id);

brcm_status_t brcm_msgbuf_upload_blob(brcm_msgbuf_t          *mb,
                                      uint8_t                 ifidx,
                                      const brcm_blob_desc_t *desc,
                                      size_t                  chunk_bytes,
                                      uint32_t                poll_limit,
                                      uint32_t               *out_chunks_sent);

/* Broadcom FullMAC asynchronous WL event & escan BSS cache */
brcm_status_t brcm_msgbuf_parse_wl_event(const uint8_t   *eth_frame,
                                         size_t           eth_len,
                                         brcm_wl_event_t *out_evt);

void brcm_bss_cache_reset(brcm_bss_cache_t *cache, uint16_t sync_id);

brcm_status_t brcm_bss_cache_ingest_escan(brcm_bss_cache_t      *cache,
                                          const brcm_wl_event_t *evt);

/* Freestanding Windows WDI TLV parsers & BSS entry list serializer */
brcm_status_t brcm_wdi_parse_scan_req(const uint8_t      *tlv_buf,
                                      size_t              tlv_len,
                                      brcm_scan_params_t *out_scan);

brcm_status_t brcm_wdi_parse_connect_req(const uint8_t         *tlv_buf,
                                         size_t                 tlv_len,
                                         brcm_connect_params_t *out_conn);

brcm_status_t brcm_wdi_parse_cipher_keys_req(const uint8_t   *tlv_buf,
                                             size_t           tlv_len,
                                             bool             is_delete,
                                             brcm_wsec_key_t *out_keys,
                                             size_t           max_keys,
                                             size_t          *out_count);

brcm_status_t brcm_wdi_parse_radio_state_req(const uint8_t *tlv_buf,
                                             size_t         tlv_len,
                                             bool          *out_radio_on);

brcm_status_t brcm_wdi_build_bss_entry_list(const brcm_bss_cache_t *cache,
                                            uint8_t                *out_buf,
                                            size_t                  out_cap,
                                            size_t                 *out_len);

brcm_status_t brcm_wdi_build_bss_entry_list_range(const brcm_bss_cache_t *cache,
                                                  uint32_t                start_idx,
                                                  uint8_t                *out_buf,
                                                  size_t                  out_cap,
                                                  size_t                 *out_len,
                                                  uint32_t               *out_next_idx);

/* Freestanding Windows WDI async indication TLV builders (dot11wificxtypes.hpp) */
typedef struct brcm_assoc_info {
    bool     valid;
    uint32_t req_raw_len;   /* wl_assoc_info.req_len */
    uint32_t resp_raw_len;  /* wl_assoc_info.resp_len */
    uint32_t flags;         /* bit 0 = reassoc */
    uint16_t req_cap;
    uint16_t req_listen;
    uint16_t resp_cap;
    uint16_t resp_status;
    uint16_t resp_aid;
} brcm_assoc_info_t;

typedef struct brcm_wdi_assoc_ies {
    const uint8_t *assoc_req_ies;
    size_t         assoc_req_ies_len;
    const uint8_t *assoc_resp_ies;
    size_t         assoc_resp_ies_len;
    uint16_t       req_cap;             /* 0 = default from capability */
    uint16_t       req_listen;          /* 0 = default 0x000A */
    uint16_t       resp_cap;            /* 0 = default from capability */
    uint16_t       resp_aid;            /* 0 = default 0xC001 */
    uint8_t        negotiated_mfp;      /* BRCM_MFP_NONE/CAPABLE/REQUIRED sent to FW */
    bool           has_negotiated_mfp;  /* true when negotiated_mfp is authoritative */
} brcm_wdi_assoc_ies_t;

/* Parse Broadcom WLC_GET_VAR("assoc_info") response & validate 802.11 IE chains */
brcm_status_t brcm_msgbuf_parse_assoc_info(const uint8_t     *buf,
                                           size_t             len,
                                           brcm_assoc_info_t *out_info);

size_t brcm_msgbuf_trim_assoc_ies(const uint8_t *buf,
                                  size_t         buf_len,
                                  size_t         hint_len,
                                  bool           is_resp);

brcm_status_t brcm_wdi_build_assoc_result_with_ies(const uint8_t             bssid[6],
                                                   const uint8_t            *ssid,
                                                   uint8_t                   ssid_len,
                                                   const uint8_t            *beacon_ies,
                                                   size_t                    beacon_ies_len,
                                                   uint16_t                  beacon_period,
                                                   uint16_t                  capability,
                                                   const brcm_wdi_assoc_ies_t *assoc_ies,
                                                   uint32_t                  assoc_status,
                                                   uint32_t                  status_code,
                                                   uint32_t                  auth_algo,
                                                   uint32_t                  cipher_algo,
                                                   uint32_t                  band_id,
                                                   uint32_t                  phy_type,
                                                   uint8_t                  *out_buf,
                                                   size_t                    out_cap,
                                                   size_t                   *out_len);

brcm_status_t brcm_wdi_build_assoc_result_ex(const uint8_t  bssid[6],
                                             const uint8_t *ssid,
                                             uint8_t        ssid_len,
                                             const uint8_t *beacon_ies,
                                             size_t         beacon_ies_len,
                                             uint16_t       beacon_period,
                                             uint16_t       capability,
                                             uint32_t       assoc_status,
                                             uint32_t       status_code,
                                             uint32_t       auth_algo,
                                             uint32_t       cipher_algo,
                                             uint32_t       band_id,
                                             uint32_t       phy_type,
                                             uint8_t       *out_buf,
                                             size_t         out_cap,
                                             size_t        *out_len);

brcm_status_t brcm_wdi_build_assoc_result(const uint8_t  bssid[6],
                                          const uint8_t *ssid,
                                          uint8_t        ssid_len,
                                          uint32_t       assoc_status,
                                          uint32_t       status_code,
                                          uint32_t       auth_algo,
                                          uint32_t       cipher_algo,
                                          uint32_t       band_id,
                                          uint32_t       phy_type,
                                          uint8_t       *out_buf,
                                          size_t         out_cap,
                                          size_t        *out_len);

brcm_status_t brcm_wdi_build_link_state_change(const uint8_t peer_mac[6],
                                               uint32_t      tx_kbps,
                                               uint32_t      rx_kbps,
                                               uint32_t      link_quality,
                                               uint8_t      *out_buf,
                                               size_t        out_cap,
                                               size_t       *out_len);

brcm_status_t brcm_wdi_build_link_state_change_ex(const uint8_t local_mac[6],
                                                  const uint8_t peer_mac[6],
                                                  uint32_t      tx_kbps,
                                                  uint32_t      rx_kbps,
                                                  uint32_t      link_quality,
                                                  uint32_t      channel,
                                                  uint32_t      band_id,
                                                  int32_t       rssi,
                                                  uint32_t      bandwidth_mhz,
                                                  uint8_t      *out_buf,
                                                  size_t        out_cap,
                                                  size_t       *out_len);

brcm_status_t brcm_wdi_build_disassociation(const uint8_t bssid[6],
                                            uint32_t      reason_code,
                                            bool          need_peer_cleanup,
                                            uint8_t      *out_buf,
                                            size_t        out_cap,
                                            size_t       *out_len);

brcm_status_t brcm_wdi_build_radio_status(bool     hw_radio_on,
                                          bool     sw_radio_on,
                                          uint8_t *out_buf,
                                          size_t   out_cap,
                                          size_t  *out_len);

/* Data path: RX buffer posting, TX submission (single & batched no-bell), TX/RX reaping */
brcm_status_t brcm_msgbuf_post_rx_buf_nobell(brcm_msgbuf_t *mb,
                                             uint32_t       pktid,
                                             uint64_t       buf_iova,
                                             uint16_t       buf_len);

brcm_status_t brcm_msgbuf_post_rx_buf(brcm_msgbuf_t *mb,
                                      uint32_t       pktid,
                                      uint64_t       buf_iova,
                                      uint16_t       buf_len);

brcm_status_t brcm_msgbuf_tx_submit_nobell(brcm_msgbuf_t *mb,
                                           uint8_t        ifidx,
                                           uint32_t       pktid,
                                           uint16_t       flow_id,
                                           const uint8_t  eth_hdr[BRCM_MSGBUF_ETH_HDR_LEN],
                                           uint64_t       data_iova,
                                           uint16_t       data_len);

brcm_status_t brcm_msgbuf_tx_submit(brcm_msgbuf_t *mb,
                                    uint8_t        ifidx,
                                    uint32_t       pktid,
                                    uint16_t       flow_id,
                                    const uint8_t  eth_hdr[BRCM_MSGBUF_ETH_HDR_LEN],
                                    uint64_t       data_iova,
                                    uint16_t       data_len);

brcm_status_t brcm_msgbuf_tx_reap(brcm_msgbuf_t        *mb,
                                  brcm_tx_completion_t *out_cmplt);

brcm_status_t brcm_msgbuf_rx_reap(brcm_msgbuf_t        *mb,
                                  brcm_rx_completion_t *out_cmplt);

/* Native 802.11 <-> 802.3 Ethernet-II WiFiCx data-path conversion */
typedef enum brcm_tx_frame_kind {
    BRCM_TX_FRAME_ETHERNET            = 0,
    BRCM_TX_FRAME_NATIVE_WIFI         = 1,
    BRCM_TX_FRAME_INVALID_NATIVE_WIFI = 2
} brcm_tx_frame_kind_t;

typedef struct brcm_tx_frame_plan {
    brcm_tx_frame_kind_t kind;
    uint16_t             frame_control;
    uint8_t              ethernet_header[BRCM_MSGBUF_ETH_HDR_LEN];
    size_t               payload_offset;
    size_t               ethernet_length;
} brcm_tx_frame_plan_t;

/*
 * Plan TX framing from the leading bytes of a NetAdapterCx packet:
 *   - 802.11 Data (ver==0, type==2) + RFC 1042 / 802.1H LLC/SNAP -> Ethernet-II
 *     (handles 24B base + 6B WDS 4-addr + 2B QoS + 4B HTC/Order).
 *   - Non-802.11-Data frames fall back cleanly to Ethernet-II passthrough.
 *   - Truncated or non-LLC/SNAP 802.11 Data frames return BRCM_OK with
 *     out_plan->kind == BRCM_TX_FRAME_INVALID_NATIVE_WIFI so caller drops them.
 */
brcm_status_t brcm_msgbuf_plan_tx_frame(const uint8_t        *prefix,
                                        size_t                prefix_len,
                                        size_t                frame_len,
                                        brcm_tx_frame_plan_t *out_plan);

/*
 * Convert a Broadcom FullMAC RX Ethernet-II frame into a From-DS 802.11 Data +
 * RFC 1042 LLC/SNAP frame (FC=0x0208, A1=DA, A2=BSSID or SA fallback, A3=SA,
 * 12-bit monotonic sequence number) for WiFiCx NdisMediumNative802_11 RX.
 */
brcm_status_t brcm_msgbuf_eth_to_dot11_rx(const uint8_t *eth_frame,
                                          size_t         eth_len,
                                          const uint8_t *bssid_opt,
                                          uint16_t       seq_num,
                                          uint8_t       *out_dot11,
                                          size_t         out_cap,
                                          size_t        *out_len);

/* Freestanding Ethernet <-> 802.11 Data + LLC/SNAP framing helpers */
brcm_status_t brcm_eth_to_dot11(const uint8_t *eth_frame,
                                size_t         eth_len,
                                const uint8_t  bssid[6],
                                uint16_t       seq_num,
                                uint8_t       *out_dot11,
                                size_t         out_cap,
                                size_t        *out_len);

brcm_status_t brcm_dot11_to_eth(const uint8_t *dot11_frame,
                                size_t         dot11_len,
                                uint8_t       *out_eth,
                                size_t         out_cap,
                                size_t        *out_len);

/* EAPOL (0x888E) Key-Info inspection & pre-association RX deferral FIFO */
#define BRCM_EAPOL_RX_QUEUE_SLOTS       8U
#define BRCM_EAPOL_RX_MAX_FRAME         512U

typedef struct brcm_eapol_rx_slot {
    uint16_t len;
    uint8_t  data[BRCM_EAPOL_RX_MAX_FRAME];
} brcm_eapol_rx_slot_t;

typedef struct brcm_eapol_rx_queue {
    brcm_eapol_rx_slot_t slots[BRCM_EAPOL_RX_QUEUE_SLOTS];
    uint32_t             head;
    uint32_t             tail;
    uint32_t             count;
    uint32_t             buffered_total;
    uint32_t             dropped_overflow;
} brcm_eapol_rx_queue_t;

/*
 * Returns true iff eth_frame is an Ethernet-II EAPOL (EtherType 0x888E) frame.
 * When EAPOL Packet Type == 3 (EAPOL-Key) and length >= 21 bytes, extracts the
 * big-endian 16-bit Key Information word (e.g. M1=0x008A, M2=0x010A, M3=0x13CA,
 * M4=0x030A) into *out_key_info; otherwise sets *out_key_info = 0.
 */
bool brcm_eapol_parse_eth_key_info(const uint8_t *eth_frame,
                                   size_t         eth_len,
                                   uint16_t      *out_key_info);

void brcm_eapol_rx_queue_init(brcm_eapol_rx_queue_t *q);
void brcm_eapol_rx_queue_clear(brcm_eapol_rx_queue_t *q);
bool brcm_eapol_rx_queue_push(brcm_eapol_rx_queue_t *q,
                              const uint8_t         *eth_frame,
                              size_t                 eth_len);
bool brcm_eapol_rx_queue_pop(brcm_eapol_rx_queue_t *q,
                             uint8_t               *out_buf,
                             size_t                 out_cap,
                             size_t                *out_len);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_WLAN_BT_BRCM_MSGBUF_H_ */

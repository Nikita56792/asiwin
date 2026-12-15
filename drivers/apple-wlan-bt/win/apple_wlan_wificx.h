/* SPDX-License-Identifier: MIT */
/*
 * apple_wlan_wificx.h - Windows 11 ARM64 WiFiCx + NetAdapterCx PCIe driver
 *                       shell for Apple Silicon Broadcom BCM4387 / BCM4388 /
 *                       BCM4378 WLAN endpoints.
 *
 * Matches:
 *   - PCI\VEN_14E4&DEV_4425 : Broadcom BCM4378 B1 (M1 / M1 Pro / M1 Max)
 *   - PCI\VEN_14E4&DEV_4433 : Broadcom BCM4387 C2 (M2 Air Mac14,2 / M1-M2 Pro/Max)
 *   - PCI\VEN_14E4&DEV_4434 : Broadcom BCM4388    (M2 / M3 / M4 Max Mac16,5)
 */

#ifndef APPLE_WLAN_WIFICX_H_
#define APPLE_WLAN_WIFICX_H_

#include <ntddk.h>
#include <wdmguid.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <wificx.h>

#include "brcm_soc.h"
#include "brcm_fw_loader.h"
#include "brcm_msgbuf.h"
#include "apple_pcie_dart_hvc.h"

#define APPLE_WLAN_POOL_TAG             'nWlA'
#define APPLE_WLAN_DMA_POOL_BYTES       (8U * 1024U * 1024U) /* 8 MiB, 16 KiB aligned */
#define APPLE_WLAN_DMA_POOL_FALLBACK    (2U * 1024U * 1024U) /* 2 MiB WinPE fallback */
#define APPLE_WLAN_RX_POOL_COUNT        512U
#define APPLE_WLAN_RX_BUF_BYTES         2048U
#define APPLE_WLAN_TX_POOL_COUNT        512U
#define APPLE_WLAN_TX_BUF_BYTES         2048U
#define APPLE_WLAN_MAX_TX_QUEUES        4U
#define APPLE_WLAN_WORK_QUEUE_DEPTH     16U
#define APPLE_WLAN_MAX_WDI_KEYS         8U
#define APPLE_WLAN_SYNC_IOCTL_MS        2000U
#define APPLE_WLAN_STARTUP_IOCTL_MS     500U
#define APPLE_WLAN_FLOWRING_WAIT_MS        500U
#define APPLE_WLAN_FLOWRING_DELETE_WAIT_MS 250U
#define APPLE_WLAN_TASK_POLL_MS            150U
#define APPLE_WLAN_CONNECT_POLL_MS         50U  /* Fast assoc event poll while connecting */
#define APPLE_WLAN_DATAPATH_POLL_MS        10U  /* 10 ms pre-MSI polled fallback */
#define APPLE_WLAN_DATAPATH_STALL_POLL_MS  250U /* 250 ms stall detector once MSI is live */
#define APPLE_WLAN_FW_TRAP_CHECK_MS        1500U /* Slow 1.5 s firmware-trap watchdog check */
#define APPLE_WLAN_BLOB_CHUNK_POLL_LIMIT   5000U /* 5000 * 100 us = 500 ms per CLM/TxCap chunk */
#define APPLE_WLAN_REAP_BATCH_MAX          64U
#define APPLE_WLAN_WDI_SCAN_DEADLINE_MS 5000U                /* < 30s PLDR; covers full 2.4+5 GHz scan */
#define APPLE_WLAN_WDI_CONN_DEADLINE_MS 8000U                /* < 30s PLDR; covers serialized join + assoc */
#define APPLE_WLAN_MAX_FW_BYTES         (4U * 1024U * 1024U)
#define APPLE_WLAN_MAX_NVRAM_BYTES      (64U * 1024U)
#define APPLE_WLAN_MAX_CLM_BYTES        (256U * 1024U)
#define APPLE_WLAN_MAX_SIG_BYTES        65536U
#define APPLE_WLAN_MAX_WDI_IND_BYTES    16384U
#define APPLE_WLAN_SYNC_IOCTL_RESP_BYTES 1024U               /* Supports assoc_info / assoc_*_ies */
#define APPLE_WLAN_FW_CONSOLE_BYTES     2048U                /* Full ARM trap header + stack trace */
#define APPLE_WLAN_WIFI6E_MAX_BPS       2402000000ULL        /* 2x2 160 MHz HE160 PHY rate */

/* ==========================================================================
 * WinPE Diagnostic Control Device & IOCTLs (\\.\AppleWlanDiag)
 * ========================================================================== */

#define APPLE_WLAN_DIAG_NT_DEVICE_NAME   L"\\Device\\AppleWlanDiag"
#define APPLE_WLAN_DIAG_DOS_DEVICE_NAME  L"\\DosDevices\\AppleWlanDiag"
#define APPLE_WLAN_DIAG_USER_PATH        L"\\\\.\\AppleWlanDiag"

#define APPLE_WLAN_DIAG_VERSION          1U
#define APPLE_WLAN_DIAG_MAX_BSSS         32U
#define APPLE_WLAN_DIAG_SCAN_TIMEOUT_MS  5000U
#define APPLE_WLAN_DIAG_CONN_TIMEOUT_MS  5000U
#define APPLE_WLAN_DIAG_CONN_MAX_MS      10000U
#define APPLE_WLAN_DIAG_MAC_TIMEOUT_MS   300U

/* Security flag bits in APPLE_WLAN_DIAG_BSS_ENTRY.security_flags */
#define APPLE_WLAN_DIAG_SEC_PRIVACY      0x00000001U
#define APPLE_WLAN_DIAG_SEC_WPA          0x00000002U
#define APPLE_WLAN_DIAG_SEC_WPA2         0x00000004U
#define APPLE_WLAN_DIAG_SEC_WPA3_SAE     0x00000008U

#define IOCTL_APPLE_WLAN_DIAG_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB01, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_WLAN_DIAG_SCAN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB02, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_APPLE_WLAN_DIAG_CONNECT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x903, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#pragma pack(push, 1)
typedef struct _APPLE_WLAN_DIAG_STATUS_OUT {
    uint32_t version;          /* Always APPLE_WLAN_DIAG_VERSION (1) */
    uint16_t vendor_id;        /* PCI Vendor ID (0x14E4) */
    uint16_t device_id;        /* PCI Device ID (0x4425 / 0x4433 / 0x4434) */
    uint16_t chip_id;          /* ChipCommon ID (0x4378 / 0x4387 / 0x4388) */
    uint8_t  fw_loaded;        /* 1 if firmware booted successfully */
    uint8_t  nvram_loaded;     /* 1 if NVRAM calibration loaded */
    uint8_t  clm_loaded;       /* 1 if CLM (.clmb) uploaded */
    uint8_t  txcap_loaded;     /* 1 if TxCap (.txcb) uploaded */
    uint8_t  msgbuf_ready;     /* 1 if MsgBuf common rings initialized */
    uint8_t  radio_up;         /* 1 if radio is enabled */
    uint8_t  mac_addr[6];      /* Permanent / active IEEE 802.11 MAC address */
    uint32_t cached_bss_count; /* Number of BSS entries in escan cache */
    int32_t  last_error;       /* NTSTATUS (0 = STATUS_SUCCESS) */
} APPLE_WLAN_DIAG_STATUS_OUT, *PAPPLE_WLAN_DIAG_STATUS_OUT;

typedef struct _APPLE_WLAN_DIAG_BSS_ENTRY {
    uint8_t  bssid[6];
    uint8_t  ssid_len;         /* 0..32 */
    uint8_t  ssid[32];
    int16_t  rssi;             /* Signal strength in dBm */
    uint16_t channel;          /* IEEE 802.11 channel number */
    uint32_t security_flags;   /* APPLE_WLAN_DIAG_SEC_* bitmask */
} APPLE_WLAN_DIAG_BSS_ENTRY, *PAPPLE_WLAN_DIAG_BSS_ENTRY;

typedef struct _APPLE_WLAN_DIAG_SCAN_OUT {
    int32_t                   status;    /* NTSTATUS (0 = STATUS_SUCCESS) */
    uint32_t                  bss_count; /* Valid entries in bss[] (0..32) */
    APPLE_WLAN_DIAG_BSS_ENTRY bss[APPLE_WLAN_DIAG_MAX_BSSS];
} APPLE_WLAN_DIAG_SCAN_OUT, *PAPPLE_WLAN_DIAG_SCAN_OUT;

typedef struct _APPLE_WLAN_DIAG_CONNECT_IN {
    uint32_t ssid_len;                   /* 1..32 */
    uint8_t  ssid[32];                   /* Target SSID bytes */
    uint32_t auth_open;                  /* 1 = open/unencrypted auth */
    uint32_t timeout_ms;                 /* 0 = default (5000ms), clamped <= 10000ms */
} APPLE_WLAN_DIAG_CONNECT_IN, *PAPPLE_WLAN_DIAG_CONNECT_IN;

typedef struct _APPLE_WLAN_DIAG_CONNECT_OUT {
    int32_t  status;                     /* NTSTATUS (0 = STATUS_SUCCESS) */
    uint8_t  connected;                  /* 1 if associated / linked up */
    uint8_t  bssid[6];                   /* Associated AP BSSID */
    uint8_t  channel;                    /* Associated IEEE 802.11 channel */
    int16_t  rssi_dbm;                   /* Associated AP RSSI in dBm */
    uint16_t reserved;
    uint32_t assoc_status;               /* Last WLC_E_SET_SSID / WLC_E_ASSOC status */
    uint32_t events_seen;                /* Count of WL events observed during attempt */
} APPLE_WLAN_DIAG_CONNECT_OUT, *PAPPLE_WLAN_DIAG_CONNECT_OUT;
#pragma pack(pop)

C_ASSERT(sizeof(APPLE_WLAN_DIAG_STATUS_OUT) == 30);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_BSS_ENTRY) == 47);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_SCAN_OUT) == 1512);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_CONNECT_IN) == 44);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_CONNECT_OUT) == 24);

/* Diagnostic connect progress step bitmask (WlanConnectStepMask) */
#define APPLE_WLAN_CSTEP_WPAIE          (1UL << 0)
#define APPLE_WLAN_CSTEP_INFRA          (1UL << 1)
#define APPLE_WLAN_CSTEP_AUTH           (1UL << 2)
#define APPLE_WLAN_CSTEP_WSEC           (1UL << 3)
#define APPLE_WLAN_CSTEP_MFP            (1UL << 4)
#define APPLE_WLAN_CSTEP_WPA_AUTH       (1UL << 5)
#define APPLE_WLAN_CSTEP_SUP_WPA        (1UL << 6)
#define APPLE_WLAN_CSTEP_JOIN_OK        (1UL << 7)
#define APPLE_WLAN_CSTEP_FLOWRING_OK    (1UL << 8)
#define APPLE_WLAN_CSTEP_PEER_ADDED     (1UL << 9)
#define APPLE_WLAN_CSTEP_ASSOC_SENT     (1UL << 10)
#define APPLE_WLAN_CSTEP_LSC_SENT       (1UL << 11)
#define APPLE_WLAN_CSTEP_M4_SENT        (1UL << 12)
#define APPLE_WLAN_CSTEP_ASSOC_IES      (1UL << 13)

typedef enum _APPLE_WLAN_WORK_KIND {
    APPLE_WLAN_WORK_NONE = 0,
    APPLE_WLAN_WORK_OPEN,
    APPLE_WLAN_WORK_SCAN,
    APPLE_WLAN_WORK_CONNECT,
    APPLE_WLAN_WORK_DISCONNECT,
    APPLE_WLAN_WORK_DOT11_RESET,
    APPLE_WLAN_WORK_SET_RADIO_STATE,
    APPLE_WLAN_WORK_ADD_CIPHER_KEYS,
    APPLE_WLAN_WORK_DELETE_CIPHER_KEYS,
    APPLE_WLAN_WORK_ASSOC_COMPLETE,
    APPLE_WLAN_WORK_DISASSOC_CLEANUP,
    APPLE_WLAN_WORK_FW_TRAP_RECOVERY,
    APPLE_WLAN_WORK_ROAM,
    APPLE_WLAN_WORK_SAE_AUTH_PARAMS,
    APPLE_WLAN_WORK_SAE_IND,
    APPLE_WLAN_WORK_START_AP,
    APPLE_WLAN_WORK_STOP_AP,
    APPLE_WLAN_WORK_SEND_AP_ASSOC_RESP,
    APPLE_WLAN_WORK_P2P_LISTEN,
    APPLE_WLAN_WORK_SEND_ACTION_FRAME,
    APPLE_WLAN_WORK_PNO_START,
    APPLE_WLAN_WORK_PNO_STOP,
    APPLE_WLAN_WORK_WOL_ADD,
    APPLE_WLAN_WORK_WOL_REMOVE,
    APPLE_WLAN_WORK_SET_POWER_DX,
    APPLE_WLAN_WORK_SET_POWER_D0,
    APPLE_WLAN_WORK_SET_PM,
    APPLE_WLAN_WORK_ABORT_SCAN,
    APPLE_WLAN_WORK_ROAM_SYNC
} APPLE_WLAN_WORK_KIND;

typedef struct _APPLE_WLAN_SAE_IND_WORK {
    UCHAR                 Bssid[6];
    UINT32                IndType;      /* BRCM_WDI_SAE_IND_* */
    UINT32                SaeStatus;
    BOOLEAN               HasRxFrame;
    brcm_sae_auth_frame_t RxFrame;
} APPLE_WLAN_SAE_IND_WORK, *PAPPLE_WLAN_SAE_IND_WORK;

typedef struct _APPLE_WLAN_WORK_ENTRY {
    APPLE_WLAN_WORK_KIND Kind;
    UINT16               MsgId;
    UINT16               PortId;
    UINT32               TransactionId;
    WIFIREQUEST          HeldRequest;   /* M3-deferred property commands (ADD/DELETE CIPHER KEYS, SAE) */
    BOOLEAN              RadioOn;
    BOOLEAN              AssocSuccess;
    UCHAR                PeerBssid[6];
    size_t               KeyCount;
    UINT32               PatternId;
    UINT32               PmMode;
    UINT16               ScanSyncId;
    union {
        brcm_scan_params_t         Scan;
        brcm_connect_params_t      Connect;
        brcm_wsec_key_t            Keys[APPLE_WLAN_MAX_WDI_KEYS];
        brcm_wdi_sae_params_t      Sae;
        APPLE_WLAN_SAE_IND_WORK    SaeInd;
        brcm_softap_params_t       SoftAp;
        brcm_ap_assoc_resp_t       ApAssocResp;
        brcm_p2p_listen_params_t   P2pListen;
        brcm_action_frame_params_t ActionFrame;
        brcm_pno_params_t          Pno;
        brcm_wol_pattern_t         WolPattern;
    } u;
} APPLE_WLAN_WORK_ENTRY, *PAPPLE_WLAN_WORK_ENTRY;

struct _APPLE_WLAN_QUEUE_CONTEXT;

typedef struct _APPLE_WLAN_BAR {
    PHYSICAL_ADDRESS PhysBase;
    ULONG            Length;
    PUCHAR           VirtBase;
} APPLE_WLAN_BAR, *PAPPLE_WLAN_BAR;

typedef struct _APPLE_WLAN_DEVICE_CONTEXT {
    WDFDEVICE               WdfDevice;
    NETADAPTER              NetAdapter;
    WDFINTERRUPT            Interrupt;
    WDFDMAENABLER           DmaEnabler;
    WDFCOMMONBUFFER         RingCommonBuf;
    WDFCOMMONBUFFER         RxCommonBuf;
    WDFCOMMONBUFFER         TxCommonBuf;
    WDFSPINLOCK             HwLock;
    WDFTIMER                TaskWatchdogTimer;
    WDFWORKITEM             WdiWorkItem;

    /* Strict 1-IOCTL-at-a-time PASSIVE_LEVEL serialization (BCM4387 FW is single-threaded) */
    KMUTEX                  WorkDrainMutex;
    KMUTEX                  IoctlMutex;
    KEVENT                  IoctlCompleteEvent;
    KEVENT                  FlowRingEvent;
    uint16_t                SyncIoctlTransId;
    BOOLEAN                 SyncIoctlDone;
    int16_t                 SyncIoctlStatus;
    uint16_t                SyncIoctlRespLen;
    UCHAR                   SyncIoctlRespBuf[APPLE_WLAN_SYNC_IOCTL_RESP_BYTES];
    UCHAR                   SyncIoctlRespTmp[APPLE_WLAN_SYNC_IOCTL_RESP_BYTES];
    UCHAR                   AssocQueryScratch[BRCM_BSS_MAX_IE_BYTES];

    /* Serialized PASSIVE_LEVEL WDI work FIFO (drained by WdiWorkItem under WorkDrainMutex) */
    APPLE_WLAN_WORK_ENTRY   WorkQueue[APPLE_WLAN_WORK_QUEUE_DEPTH];
    UINT32                  WorkQueueHead;
    UINT32                  WorkQueueTail;
    UINT32                  WorkQueueCount;
    APPLE_WLAN_WORK_ENTRY   ActiveWorkEntry;
    brcm_connect_params_t   DiagConnectScratch;

    /* PCI config space access (needed for BAR0 window register 0x80 / 0x70) */
    BUS_INTERFACE_STANDARD  PciBusIf;
    BOOLEAN                 HasPciBusIf;
    USHORT                  VendorId;
    USHORT                  DeviceId;

    /* Mapped PCIe BAR0 (registers) & BAR2 (TCM RAM) */
    APPLE_WLAN_BAR          Bar0;
    APPLE_WLAN_BAR          Bar2;

    /* Core freestanding driver instances */
    brcm_bus_ops_t          BusOps;
    brcm_device_t           BrcmDev;
    brcm_dma_pool_t         DmaPool;
    brcm_pcie_shared_info_t SharedInfo;
    brcm_msgbuf_t           MsgBuf;

    /* Aligned MsgBuf DMA pool window (16 KiB DART-aligned, EL2 DART-mapped IOVA) */
    PUCHAR                  RingPoolVa;
    UINT64                  RingPoolPa;
    UINT64                  RingPoolIova;
    SIZE_T                  RingPoolBytes;
    BOOLEAN                 RingPoolDartMapped;

    /* RX staging DMA slab (16 KiB DART-aligned, EL2 DART-mapped IOVA) */
    PUCHAR                  RxSlabVa;
    UINT64                  RxSlabPa;
    UINT64                  RxSlabIova;
    SIZE_T                  RxSlabBytes;
    BOOLEAN                 RxSlabDartMapped;

    /* TX staging bounce DMA slab (16 KiB DART-aligned, 32-bit EL2 DART-mapped IOVA) */
    PUCHAR                  TxSlabVa;
    UINT64                  TxSlabPa;
    UINT64                  TxSlabIova;
    SIZE_T                  TxSlabBytes;
    BOOLEAN                 TxSlabDartMapped;
    BOOLEAN                 TxSlotBusy[APPLE_WLAN_TX_POOL_COUNT];
    struct _APPLE_WLAN_QUEUE_CONTEXT *TxSlotOwner[APPLE_WLAN_TX_POOL_COUNT];
    UINT32                  TxSlotCursor;

    /* Pending RXBUF_POST retry tracker & batched TX/RX reap scratch (zero stack pressure) */
    brcm_rx_repost_tracker_t RxRepostTracker;
    brcm_tx_completion_t     TxReapBatch[APPLE_WLAN_REAP_BATCH_MAX];
    brcm_rx_completion_t     RxReapBatch[APPLE_WLAN_REAP_BATCH_MAX];
    BOOLEAN                  RxNotificationEnabled;
    ULONGLONG                LastFwTrapCheckTicks;
    UINT32                   PowerSaveMode;       /* BRCM_PM_OFF(0) default; reg PowerSaveMode */
    BOOLEAN                  DiagRegistryEnabled; /* Default FALSE; reg EnableDiagRegistry */

    /* Active NetAdapterCx queues, WiFiCx peer tracking & Broadcom TX FlowRing */
    NETPACKETQUEUE          TxQueues[APPLE_WLAN_MAX_TX_QUEUES];
    NETPACKETQUEUE          RxQueue;
    uint16_t                ActiveTxFlowId;
    uint16_t                DeletingTxFlowId;
    UINT16                  RxDot11Seq;
    volatile LONG           PacketFilter;
    BOOLEAN                 IsMessageSignaled;
    BOOLEAN                 PeerAdded;
    UCHAR                   AddedPeerMac[6];
    UINT32                  LinkStateNonce;
    UINT32                  LastIndicatedBssCount;

    /* Retained regulatory/calibration blobs uploaded via clmload / txcapload */
    PUCHAR                  ClmBuf;
    SIZE_T                  ClmLen;
    PUCHAR                  TxCapBuf;
    SIZE_T                  TxCapLen;
    BOOLEAN                 ClmUploaded;
    BOOLEAN                 TxCapUploaded;

    /* Async escan BSS cache & link state */
    brcm_bss_cache_t        BssCache;
    brcm_bss_cache_t       *BssCachePrev;   /* Retained cross-scan BSS lookup cache for AssocResult */
    UINT32                  BssPrevCursor;
    UINT16                  NextScanSyncId;
    BOOLEAN                 Connected;
    BOOLEAN                 LinkUp;
    BOOLEAN                 AssocFailed;
    BOOLEAN                 AssocIndicated; /* TRUE only after ASSOC_RESULT + LinkState + M4 */
    UINT8                   NegotiatedMfp;  /* Actual MFP mode sent to FW on active join */
    BOOLEAN                 HaveAssocInfo;
    brcm_assoc_info_t       AssocInfo;
    UCHAR                   AssocReqIes[BRCM_BSS_MAX_IE_BYTES];
    UINT16                  AssocReqIesLen;
    UCHAR                   AssocRespIes[BRCM_BSS_MAX_IE_BYTES];
    UINT16                  AssocRespIesLen;
    brcm_eapol_rx_queue_t   EapolRxHold;    /* Defers pre-assoc 0x888E M1 until AssocIndicated */
    UCHAR                   EapolDrainBuf[BRCM_EAPOL_RX_MAX_FRAME];
    BOOLEAN                 DiagPublishRequested;
    UCHAR                   ConnectedBssid[6];
    UINT8                   ConnectedChannel;
    UINT8                   ConnectedBand;      /* BRCM_BAND_2G / 5G / 6G */
    UINT16                  ConnectedChanspec;
    INT16                   ConnectedRssi;
    UINT32                  AssocStatus;
    UINT32                  LastDisassocReason;
    UINT32                  EventsSeen;
    UCHAR                   EventScratch[BRCM_MSGBUF_EVENT_BUF_BYTES];

    /* Milestone M7: WPA3-SAE, Roaming, SoftAP, P2P, PNO, WoWLAN & S0ix Retention */
    BOOLEAN                 SaeInProgress;
    UCHAR                   SaePeerBssid[6];
    UINT16                  SaeChanspec;
    ULONG                   SaeCommitSent;
    ULONG                   SaeConfirmSent;
    ULONG                   SaeStatusInds;
    brcm_roam_policy_t      RoamPolicy;
    BOOLEAN                 SoftApActive;
    brcm_softap_params_t    ActiveSoftAp;
    BOOLEAN                 P2pListening;
    BOOLEAN                 PnoActive;
    brcm_pno_params_t       ActivePno;
    brcm_wol_pattern_t      WolPatterns[BRCM_WOL_MAX_PATTERNS];
    ULONG                   ActiveWolMask;
    BOOLEAN                 S0ixRetentionEnabled;
    BOOLEAN                 S0ixRetained;
    ULONG                   S0ixWarmResumes;
    ULONG                   S0ixColdFallbacks;

    /* WiFiCx async WDI task tracking & deferred indication flags */
    UINT16                  StationPortId;
    UINT32                  ActiveScanTxId;
    UINT16                  ActiveScanPortId;
    UINT16                  ActiveScanMsgId;
    BOOLEAN                 ScanTaskPending;
    BOOLEAN                 ScanV1FallbackTried;
    NDIS_STATUS             PendingScanStatus;
    ULONGLONG               ScanTaskDeadlineTicks;
    uint16_t                ScanIoctlTransId;
    brcm_scan_params_t      LastScanParams;

    UINT32                  ActiveConnectTxId;
    UINT16                  ActiveConnectPortId;
    UINT16                  ActiveConnectMsgId;
    BOOLEAN                 ConnectTaskPending;
    NDIS_STATUS             PendingConnectStatus;
    ULONGLONG               ConnectTaskDeadlineTicks;
    uint16_t                ConnectIoctlTransId;
    UCHAR                   TargetSsid[BRCM_MSGBUF_MAX_SSID_LEN];
    UINT8                   TargetSsidLen;
    UINT32                  TargetAuthAlgo;
    UINT32                  TargetCipherAlgo;

    /* Connect, key & data-path diagnostic telemetry (published to HKLM device params) */
    UINT8                   NegotiatedJoinVer;
    UINT8                   NegotiatedScanVer;
    ULONG                   JoinVerRaw;
    ULONG                   ScanVerRaw;
    BOOLEAN                 EventMsgsNegotiated;
    BOOLEAN                 EventMsgsUseExt;
    UINT8                   EventMsgsLen;
    LONG                    EventMsgsLastErr;
    ULONG                   RxAdvanceCalls;
    ULONG                   RxReapedAdvance;
    ULONG                   RxDroppedNoAssoc;
    ULONG                   RxEatenDiagPump;
    ULONG                   RxEmitFail;
    ULONG                   RxNoRingSpace;
    ULONG                   RxBadPktId;
    BOOLEAN                 RxQueueCancelled;
    ULONG                   ConnectStepMask;
    ULONG                   ConnectJoinVer;
    LONG                    ConnectJoinErr;
    ULONG                   KeysInstalledCount;
    ULONG                   TxSubmittedCount;
    ULONG                   TxCompletedCount;
    ULONG                   TxNative80211Count;
    ULONG                   TxDroppedCount;
    ULONG                   RxDeliveredCount;
    ULONG                   RxNative80211Count;
    ULONG                   LastConnectWsec;
    ULONG                   LastConnectWpaAuth;
    ULONG                   LastConnectMfp;
    ULONG                   LastConnectWpaIeLen;
    char                    LastConnectStepName[24];
    UCHAR                   LastConnectSsid[BRCM_MSGBUF_MAX_SSID_LEN + 1U];
    UINT8                   LastConnectSsidLen;

    /* WPA2/EAPOL & secure-connect telemetry (never overwritten by Open fallback) */
    ULONG                   EapolRxCount;
    ULONG                   EapolTxCount;
    ULONG                   EapolTxM4Count;
    ULONG                   AddKeyWaitMs;
    ULONG                   EapolRxFirstKeyInfo;
    ULONG                   EapolTxFirstKeyInfo;
    ULONG                   EapolRxLastKeyInfo;
    ULONG                   EapolTxLastKeyInfo;
    ULONG                   EapolRxDroppedPreAssoc;
    ULONG                   EapolRxBufferedPreAssoc;
    UCHAR                   LastSecConnectSsid[BRCM_MSGBUF_MAX_SSID_LEN + 1U];
    UINT8                   LastSecConnectSsidLen;
    ULONG                   LastSecWsec;
    ULONG                   LastSecWpaAuth;
    ULONG                   LastSecMfp;
    ULONG                   LastSecWpaIeLen;
    ULONG                   LastSecAssocReqIeLen;
    ULONG                   LastSecAssocRespIeLen;
    UCHAR                   LastSecTargetBssid[6];
    UCHAR                   LastSecConnBssid[6];
    ULONG                   LastSecBcnMeta;
    char                    LastSecBcnRsnHex[160];
    char                    LastSecReqRsnHex[160];
    char                    LastSecBcnTags[256];
    char                    LastSecBcnFullHex[768];
    char                    LastSecAssocParamsHex[128];
    LONG                    WsecKeyLastErr;
    ULONG                   WsecKeyCountOk;
    ULONG                   WsecKeyCountFail;

    /* Firmware trap detection, rate-limited auto-recovery & quirk patch telemetry */
    brcm_fw_trap_recovery_t TrapRecovery;
    BOOLEAN                 FwTrapDetected;
    BOOLEAN                 FwRecoveryPending;
    ULONG                   FwTrapCount;
    ULONG                   FwRecoveryCount;
    ULONG                   LastTrapAddr;
    ULONG                   LastTrapFlags;
    ULONG                   LastTrapD2hMb;
    ULONG                   FwQuirkPatches;

    UINT32                  ActiveDisconnectTxId;
    UINT16                  ActiveDisconnectPortId;
    BOOLEAN                 DisconnectTaskPending;

    ULONG                   PendingWdiIndFlags;

    /* Cached link / MAC & firmware diagnostic state */
    UCHAR                   MacAddress[6];
    uint16_t                MacIoctlTransId;
    uint16_t                DiagScanIoctlTransId;
    BOOLEAN                 DiagScanIoctlDone;
    int16_t                 DiagScanIoctlStatus;
    brcm_fw_boot_diag_t     FwDiag;
    NTSTATUS                FwLoadStatus;
    BOOLEAN                 FwReady;
    BOOLEAN                 RadioOn;
    BOOLEAN                 RadioBroughtUp;
    BOOLEAN                 DeviceQuiesced;
    BOOLEAN                 SelfManagedIoStarted;
    BOOLEAN                 AdapterStarted;
    ULONG                   PendingMsiMask;
    volatile LONG           MsiCount;
    volatile LONG           WdiCmdCount;
    UINT16                  LastWdiMsgId;
    volatile LONG           DiagStopping;
} APPLE_WLAN_DEVICE_CONTEXT, *PAPPLE_WLAN_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_WLAN_DEVICE_CONTEXT, AppleWlanGetDeviceContext)

typedef struct _APPLE_WLAN_ADAPTER_CONTEXT {
    WDFDEVICE               WdfDevice;
    NETADAPTER              NetAdapter;
} APPLE_WLAN_ADAPTER_CONTEXT, *PAPPLE_WLAN_ADAPTER_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_WLAN_ADAPTER_CONTEXT, AppleWlanGetAdapterContext)

typedef struct _APPLE_WLAN_QUEUE_CONTEXT {
    WDFDEVICE               WdfDevice;
    NETPACKETQUEUE          Queue;
    BOOLEAN                 IsTx;
    BOOLEAN                 NotificationEnabled;
    UINT32                  NextPktId;
    UINT32                  ReadyToComplete;
    NET_EXTENSION           VirtualAddressExtension;
} APPLE_WLAN_QUEUE_CONTEXT, *PAPPLE_WLAN_QUEUE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_WLAN_QUEUE_CONTEXT, AppleWlanGetQueueContext)

/* Driver entry & dispatch */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD                 AppleWlanBtEvtDriverDeviceAdd;
EVT_WDF_DRIVER_UNLOAD                     AppleWlanBtEvtDriverUnload;

/* WLAN WiFiCx / NetAdapterCx device lifecycle */
NTSTATUS AppleWlanInitDevice(_Inout_ PWDFDEVICE_INIT DeviceInit);

EVT_WDF_DEVICE_PREPARE_HARDWARE           AppleWlanEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE           AppleWlanEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY                   AppleWlanEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT                    AppleWlanEvtD0Exit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT       AppleWlanEvtSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP    AppleWlanEvtSelfManagedIoCleanup;
EVT_WDF_INTERRUPT_ISR                     AppleWlanEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC                     AppleWlanEvtInterruptDpc;
EVT_WDF_INTERRUPT_ENABLE                  AppleWlanEvtInterruptEnable;
EVT_WDF_INTERRUPT_DISABLE                 AppleWlanEvtInterruptDisable;
EVT_WDF_TIMER                             AppleWlanEvtTaskWatchdogTimer;
EVT_WDF_WORKITEM                          AppleWlanEvtWdiWorkItem;

/* WLAN WinPE Diagnostic Control Device */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleWlanDiagInit(_In_ WDFDRIVER Driver);
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleWlanDiagEnsureControlDevice(_In_ WDFDRIVER Driver);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID     AppleWlanDiagDeleteControlDevice(VOID);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID     AppleWlanDiagDriverUnload(VOID);
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL        AppleWlanDiagEvtIoDeviceControl;

/* WiFiCx callbacks */
EVT_WIFI_DEVICE_SEND_COMMAND              AppleWlanEvtWificxSendCommand;
EVT_WIFI_DEVICE_CREATE_ADAPTER            AppleWlanEvtWificxCreateAdapter;
EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE   AppleWlanEvtWificxCreateP2pDevice;

/* NetAdapterCx TX/RX datapath & receive-filter callbacks */
EVT_NET_ADAPTER_SET_RECEIVE_FILTER        AppleWlanEvtSetReceiveFilter;
EVT_NET_ADAPTER_CREATE_TXQUEUE            AppleWlanEvtCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE            AppleWlanEvtCreateRxQueue;
EVT_PACKET_QUEUE_ADVANCE                  AppleWlanEvtTxQueueAdvance;
EVT_PACKET_QUEUE_ADVANCE                  AppleWlanEvtRxQueueAdvance;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED AppleWlanEvtQueueSetNotification;
EVT_PACKET_QUEUE_START                    AppleWlanEvtQueueStart;
EVT_PACKET_QUEUE_CANCEL                   AppleWlanEvtQueueCancel;
EVT_WDF_OBJECT_CONTEXT_CLEANUP            AppleWlanEvtRxQueueCleanup;

#endif /* APPLE_WLAN_WIFICX_H_ */

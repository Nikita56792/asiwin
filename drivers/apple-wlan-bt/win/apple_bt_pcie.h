/* SPDX-License-Identifier: MIT */
/*
 * apple_bt_pcie.h - Windows 11 ARM64 KMDF PCIe Bluetooth HCI Transport Shell
 *                   for Apple Silicon Broadcom BCM4387 / BCM4388 / BCM4378.
 *
 * Matches:
 *   - PCI\VEN_14E4&DEV_5F69 : Broadcom BCM4378 BT PCIe (M1)
 *   - PCI\VEN_14E4&DEV_5F71 : Broadcom BCM4387 BT PCIe (M2 Air / Pro / Max)
 *   - PCI\VEN_14E4&DEV_5F72 : Broadcom BCM4388 BT PCIe (M2 / M3 / M4 Max Mac16,5)
 */

#ifndef APPLE_BT_PCIE_H_
#define APPLE_BT_PCIE_H_

#include <ntddk.h>
#include <wdmguid.h>
#include <wdf.h>
#include <bthxddi.h>

#include "brcm_soc.h"
#include "brcm_bt_pcie.h"
#include "apple_pcie_dart_hvc.h"

#define APPLE_BT_POOL_TAG               'tBlA'
#define APPLE_BT_DMA_POOL_BYTES         (3U * 1024U * 1024U) /* 3 MiB single-bank: IPC rings + RTI FW */
#define APPLE_BT_DMA_POOL_FALLBACK_BYTES (2U * 1024U * 1024U) /* 2 MiB fallback if 3 MiB contiguous unavailable */
#define APPLE_BT_MAX_PATCHRAM_BYTES     (2U * 1024U * 1024U) /* BCM4387=482 KiB, BCM4388=622 KiB */
#define APPLE_BT_MAX_PTB_BYTES          (64U * 1024U)

/* ==========================================================================
 * WinPE Diagnostic Control Device & IOCTL (\\.\AppleBtDiag)
 * ========================================================================== */

#define APPLE_BT_DIAG_NT_DEVICE_NAME    L"\\Device\\AppleBtDiag"
#define APPLE_BT_DIAG_DOS_DEVICE_NAME   L"\\DosDevices\\AppleBtDiag"
#define APPLE_BT_DIAG_USER_PATH         L"\\\\.\\AppleBtDiag"

#define APPLE_BT_DIAG_VERSION           1U
#define APPLE_BT_DIAG_CMD_TIMEOUT_MS    250U
#define APPLE_BT_DIAG_MAX_DEVICES       32U
#define APPLE_BT_DIAG_SCAN_DEFAULT_MS   4000U
#define APPLE_BT_DIAG_SCAN_MAX_MS       10000U

#define IOCTL_APPLE_BT_DIAG_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB03, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_BT_DIAG_EXT_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB04, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_BT_DIAG_SCAN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x912, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#pragma pack(push, 1)
typedef struct _APPLE_BT_DIAG_STATUS_OUT {
    uint32_t version;          /* Always APPLE_BT_DIAG_VERSION (1) */
    uint16_t vendor_id;        /* PCI Vendor ID (0x14E4) */
    uint16_t device_id;        /* PCI Device ID (0x5F69 / 0x5F71 / 0x5F72) */
    uint8_t  fw_staged;        /* 1 if PatchRAM/RTI (.bin/.hcd) blob staged from disk */
    uint8_t  patchram_done;    /* 1 if firmware boot/PatchRAM completed (READY) */
    uint8_t  hci_reset_ok;     /* 1 if HCI_Reset (0x0C03) returned status 0x00 */
    uint8_t  hci_version;      /* HCI_Version from Read_Local_Version_Information */
    uint16_t lmp_subversion;   /* LMP_Subversion from Read_Local_Version_Information */
    uint8_t  bd_addr[6];       /* 6-byte BD_ADDR from HCI_Read_BD_ADDR (wire order) */
    int32_t  last_error;       /* NTSTATUS (0 = STATUS_SUCCESS) */
} APPLE_BT_DIAG_STATUS_OUT, *PAPPLE_BT_DIAG_STATUS_OUT;

typedef struct _APPLE_BT_DIAG_EXT_STATUS_OUT {
    uint32_t version;          /* Always APPLE_BT_DIAG_VERSION (1) */
    uint16_t vendor_id;        /* PCI Vendor ID (0x14E4) */
    uint16_t device_id;        /* PCI Device ID (0x5F69 / 0x5F71 / 0x5F72) */
    uint32_t bar0_len;         /* Mapped BAR0 length */
    uint32_t bar2_len;         /* Mapped BAR2 length */
    uint32_t init_bootstage;   /* BAR2_BOOTSTAGE before boot */
    uint32_t last_bootstage;   /* Last BAR2_BOOTSTAGE observed */
    uint32_t init_rti_status;  /* BAR2_RTI_STATUS before boot */
    uint32_t last_rti_status;  /* Last BAR2_RTI_STATUS observed */
    uint32_t fail_stage;       /* brcm_bt_fail_stage_t */
    uint32_t fail_ring;        /* Ring ID if fail_stage == CREATE_COMP/XFER */
    uint32_t ctrl_msgs_sent;   /* Control ring messages submitted */
    uint32_t ctrl_acks_rcvd;   /* Control ring ACKs received */
    uint32_t ptb_chunks_sent;  /* Number of 0xFE0D PTB chunks acknowledged */
    uint32_t host_win_size;    /* Programmed BAR0_HOST_WINDOW_SIZE */
    uint64_t ctx_iova;         /* Converged IPC context DMA address */
    uint64_t fw_iova;          /* Staged RTI firmware DMA address */
    uint64_t host_win_base;    /* Programmed BAR0_HOST_WINDOW_{HI,LO} */
    uint8_t  rti_booted;       /* 1 if RTI reached state 2 */
    uint8_t  rings_ready;      /* 1 if Converged IPC rings created */
    uint8_t  fw_is_rti;        /* 1 if binary Apple RTI format */
    uint8_t  flr_attempted;    /* 1 if dirty-boot FLR recovery was executed */
    int32_t  last_error;       /* NTSTATUS */
} APPLE_BT_DIAG_EXT_STATUS_OUT, *PAPPLE_BT_DIAG_EXT_STATUS_OUT;

typedef struct _APPLE_BT_DIAG_SCAN_IN {
    uint32_t timeout_ms;       /* 0 = default (4000ms), clamped [200..10000] */
    uint32_t scan_mode;        /* 0 = BLE + Classic, 1 = BLE only, 2 = Classic only */
} APPLE_BT_DIAG_SCAN_IN, *PAPPLE_BT_DIAG_SCAN_IN;

typedef struct _APPLE_BT_DIAG_DEVICE {
    uint8_t  bd_addr[6];       /* 6-byte BD_ADDR (wire order) */
    int8_t   rssi;             /* Signal strength in dBm */
    uint8_t  is_le;            /* 1 = BLE, 0 = Classic BR/EDR */
    uint8_t  addr_type;        /* BLE address type (0 = public, 1 = random) */
    uint8_t  name_len;         /* 0..32 */
    uint8_t  name[32];         /* Local name from BLE AD or Classic EIR */
} APPLE_BT_DIAG_DEVICE, *PAPPLE_BT_DIAG_DEVICE;

typedef struct _APPLE_BT_DIAG_SCAN_OUT {
    int32_t              status;       /* NTSTATUS (0 = STATUS_SUCCESS) */
    uint32_t             device_count; /* Valid entries in devices[] (0..32) */
    APPLE_BT_DIAG_DEVICE devices[APPLE_BT_DIAG_MAX_DEVICES];
} APPLE_BT_DIAG_SCAN_OUT, *PAPPLE_BT_DIAG_SCAN_OUT;
#pragma pack(pop)

C_ASSERT(sizeof(APPLE_BT_DIAG_STATUS_OUT) == 24);
C_ASSERT(sizeof(APPLE_BT_DIAG_EXT_STATUS_OUT) == 88);
C_ASSERT(sizeof(APPLE_BT_DIAG_SCAN_IN) == 8);
C_ASSERT(sizeof(APPLE_BT_DIAG_DEVICE) == 42);
C_ASSERT(sizeof(APPLE_BT_DIAG_SCAN_OUT) == 1352);
C_ASSERT((BRCM_BT_ACL_MAX_PAYLOAD - 4U) >= 259U);

#define APPLE_BT_HCI_PKT_SCO_DATA       0x03U

typedef struct _APPLE_BT_BAR {
    PHYSICAL_ADDRESS PhysBase;
    ULONG            Length;
    PUCHAR           VirtBase;
} APPLE_BT_BAR, *PAPPLE_BT_BAR;

typedef struct _APPLE_BT_DEVICE_CONTEXT {
    WDFDEVICE               WdfDevice;
    WDFINTERRUPT            Interrupt;
    WDFDMAENABLER           DmaEnabler;
    WDFCOMMONBUFFER         IpcCommonBuf;
    WDFQUEUE                IoQueue;
    WDFQUEUE                PendingEventReadQueue;
    WDFQUEUE                PendingAclReadQueue;
    WDFQUEUE                PendingScoReadQueue;
    WDFQUEUE                PendingWriteQueue;
    WDFDEVICE               BthxChildPdo;
    WDFSPINLOCK             IpcLock;
    WDFTIMER                PollTimer;
    BOOLEAN                 PollTimerRunning;
    BOOLEAN                 DiagRegistryEnabled; /* Default FALSE; reg EnableDiagRegistry */
    WDFWORKITEM             BthxDiagWorkItem;
    volatile LONG           EventDrainActive;
    volatile LONG           EventDrainRequested;
    volatile LONG           AclDrainActive;
    volatile LONG           AclDrainRequested;
    volatile LONG           ScoDrainActive;
    volatile LONG           ScoDrainRequested;
    volatile LONG           WriteDrainActive;
    volatile LONG           WriteDrainRequested;
    volatile LONG           BthxDiagDirty;
    volatile LONG           DiagBthxGetVer;
    volatile LONG           DiagBthxSetVer;
    volatile LONG           DiagBthxQueryCaps;
    volatile LONG           DiagBthxWriteHci;
    volatile LONG           DiagBthxReadHci;
    volatile LONG           DiagBthxReadEvents;
    volatile LONG           DiagBthxReadAcl;
    volatile LONG           DiagBthxReadSco;
    volatile LONG           DiagLastWriteOpcode;
    volatile LONG           DiagLastCompletedOpcode;
    volatile LONG64         LastDiagFlushTicks;

    BUS_INTERFACE_STANDARD          PciBusIf;
    BOOLEAN                         HasPciBusIf;
    DEVICE_RESET_INTERFACE_STANDARD ResetInterface;
    BOOLEAN                         HasResetInterface;
    USHORT                          VendorId;
    USHORT                          DeviceId;

    APPLE_BT_BAR            Bar0;
    APPLE_BT_BAR            Bar2;

    brcm_bus_ops_t          BusOps;
    brcm_device_t           BrcmDev;
    brcm_dma_pool_t         DmaPool;
    brcm_bt_pcie_t          BtIpc;

    /* EL2 PCIe DART-mapped IPC DMA pool tracking (unmapped in ReleaseHardware) */
    UINT64                  IpcPoolPa;
    UINT64                  IpcPoolIova;
    SIZE_T                  IpcPoolBytes;
    BOOLEAN                 IpcPoolDartMapped;

    /* Staged PatchRAM / RTI (.bin / .hcd) & RF calibration (.ptb) firmware blobs */
    PUCHAR                  PatchRamBuf;
    SIZE_T                  PatchRamLen;
    PUCHAR                  PtbBuf;
    SIZE_T                  PtbLen;
    BOOLEAN                 FwStaged;
    BOOLEAN                 FwIsRti;
    BOOLEAN                 PatchRamLoaded;
    BOOLEAN                 RingsReady;
    BOOLEAN                 BootAttempted;
    BOOLEAN                 FlrAttempted;
    UINT32                  InitBootstage;
    UINT32                  InitRtiStatus;
    UINT32                  LastBootstage;
    UINT32                  LastRtiStatus;
    UINT32                  LastFailStage;
    UINT32                  LastFailRing;
    UINT32                  PtbChunksSent;
    UINT64                  LastFwIova;

    /* WinPE BLE / Classic discovery cache */
    brcm_bt_scan_list_t     ScanList;

    /* Cached HCI diagnostic status (populated by boot/snoop or WinPE diag probe) */
    BOOLEAN                 HciResetOk;
    BOOLEAN                 PostPatchResetDone;
    BOOLEAN                 EventMaskSet;
    BOOLEAN                 HasLocalVer;
    BOOLEAN                 HasBdAddr;
    UINT8                   HciVersion;
    UINT16                  LmpSubversion;
    UCHAR                   BdAddr[6];
    NTSTATUS                LastError;

    BTHX_VERSION            BthxVersion;
    ULONG                   PendingMsiMask;
    volatile LONG           MsiCount;
    UINT32                  ResetMethod;      /* 0=none, 1=FLR, 2=PM_D3_D0 */
    NTSTATUS                ResetStatus;
    UINT32                  ResetBar0WrBytes; /* SetBusData probe result on BAR0 */
    UINT32                  CfgSubsysPre;     /* PCI cfg 0x88 before boot/reset */
    UINT32                  PcieDevCap;
    UINT32                  PcieDevCtl;
    UINT32                  PcieLnkCtl;
    UINT32                  PmCsr;
    BOOLEAN                 TransportReady;
    BOOLEAN                 DeviceQuiesced;
    BOOLEAN                 SelfManagedIoStarted;
    BOOLEAN                 D0RetentionEnabled;
    BOOLEAN                 WakeCapableEnabled;
    BOOLEAN                 WarmRetained;
    ULONG                   WarmResumeCount;
    ULONG                   ColdFallbackCount;
    volatile LONG           DiagStopping;
} APPLE_BT_DEVICE_CONTEXT, *PAPPLE_BT_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BT_DEVICE_CONTEXT, AppleBtGetDeviceContext)

typedef struct _APPLE_BT_PDO_CONTEXT {
    PAPPLE_BT_DEVICE_CONTEXT ParentFdoCtx;
} APPLE_BT_PDO_CONTEXT, *PAPPLE_BT_PDO_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_BT_PDO_CONTEXT, AppleBtGetPdoContext)

/* Called by AppleWlanBtEvtDriverDeviceAdd for PCI\VEN_14E4&DEV_5F* */
NTSTATUS AppleBtInitDevice(_Inout_ PWDFDEVICE_INIT DeviceInit);

EVT_WDF_DEVICE_PREPARE_HARDWARE           AppleBtEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE           AppleBtEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY                         AppleBtEvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED AppleBtEvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT                          AppleBtEvtD0Exit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT       AppleBtEvtSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP    AppleBtEvtSelfManagedIoCleanup;
EVT_WDF_INTERRUPT_ISR                     AppleBtEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC                     AppleBtEvtInterruptDpc;
EVT_WDF_TIMER                             AppleBtEvtPollTimer;
EVT_WDF_WORKITEM                          AppleBtEvtBthxDiagWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL        AppleBtEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL AppleBtEvtIoInternalDeviceControl;

/* Bluetooth WinPE Diagnostic Control Device */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleBtDiagInit(_In_ WDFDRIVER Driver);
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS AppleBtDiagEnsureControlDevice(_In_ WDFDRIVER Driver);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID     AppleBtDiagDeleteControlDevice(VOID);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID     AppleBtDiagDriverUnload(VOID);
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL        AppleBtDiagEvtIoDeviceControl;

/* Shared PnP device lifetime refcount (implemented in apple_wlan_wificx.c) */
VOID AppleWlanBtOnPnpDeviceStarted(VOID);
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID AppleWlanBtOnPnpDeviceStopped(VOID);

#endif /* APPLE_BT_PCIE_H_ */

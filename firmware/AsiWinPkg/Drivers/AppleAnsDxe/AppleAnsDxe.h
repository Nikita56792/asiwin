/** @file
  Register definitions, Linear-SQ/NVMMU descriptors, and protocol state for
  AppleAnsDxe (Apple Silicon ANS2 NVMe UEFI BlockIo driver for M1/M2/M4).

  Enables permanent dual-boot from the internal Apple NVMe SSD:
    1. Attaches to EL2-booted ANS2 RTKit (BOOT_STATUS == 0xDE71CE55) and SART.
    2. Runs Apple Linear-SQ + NVMMU queues (both M1/M2 unified-BAR and M4 split-BAR).
    3. Publishes EFI_BLOCK_IO_PROTOCOL + EFI_DEVICE_PATH_PROTOCOL so EDK2
       PartitionDxe + FatDxe mount the internal Windows ESP and launch
       \EFI\Microsoft\Boot\bootmgfw.efi -> winload.efi -> ntoskrnl.exe.
    4. Cleanly shuts down NVMe queues on EVT_SIGNAL_EXIT_BOOT_SERVICES while
       keeping ANS2 RTKit live so Windows AppleAns.sys attaches seamlessly.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef APPLE_ANS_DXE_H_
#define APPLE_ANS_DXE_H_

#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

//
// Standard NVMe controller registers inside NvmeBase.
//
#define ANS_NVME_CAP                  0x0000U
#define ANS_NVME_CC                   0x0014U
#define ANS_NVME_CC_EN                (1U << 0)
#define ANS_NVME_CC_SHN_MASK          (3U << 14)
#define ANS_NVME_CC_SHN_NORMAL        (1U << 14)
#define ANS_NVME_CC_IOSQES_IOCQES     ((7U << 16) | (4U << 20)) // Apple ANS2: IOSQES=7 (0x00470000), IOCQES=4, MPS=0
#define ANS_NVME_CSTS                 0x001CU
#define ANS_NVME_CSTS_RDY             (1U << 0)
#define ANS_NVME_CSTS_CFS             (1U << 1)
#define ANS_NVME_CSTS_SHST_MASK       (3U << 2)
#define ANS_NVME_CSTS_SHST_DONE       (2U << 2)
#define ANS_NVME_AQA                  0x0024U
#define ANS_NVME_ASQ                  0x0028U
#define ANS_NVME_ACQ                  0x0030U
#define ANS_NVME_DB_ACQ               0x1004U
#define ANS_NVME_DB_IOCQ              0x100CU

//
// Apple ANS2 controller + M4 IOQ registers inside NvmeBase.
//
#define ANS_NVME_IOQ_CMDS             0x1200U
#define ANS_NVME_IOQ_CQES             0x1208U
#define ANS_NVME_MAX_PEND_CMDS_CTRL   0x1210U
#define ANS_NVME_BOOT_STATUS          0x1300U
#define ANS_NVME_BOOT_STATUS_OK       0xDE71CE55U

//
// Apple Linear-SQ + NVMMU registers inside NvmmuBase (== NvmeBase on M1/M2
// and on M4 unified reg[9] 0x60000 BAR; reg[3] throws L2C bus errors on M4).
// ANS_NVMMU_TCB_STAT at 0x28120 matches Linux apple.c and Windows AppleAns.sys.
//
#define ANS_NVME_LINEAR_SQ_CTRL       0x24908U
#define ANS_NVME_LINEAR_SQ_CTRL_EN    (1U << 0)
#define ANS_NVME_DB_LINEAR_ASQ        0x2490CU
#define ANS_NVME_DB_LINEAR_IOSQ       0x24910U

#define ANS_NVMMU_NUM                 0x28100U
#define ANS_NVMMU_ASQ_BASE            0x28108U
#define ANS_NVMMU_IOSQ_BASE           0x28110U
#define ANS_NVMMU_TCB_INVAL           0x28118U
#define ANS_NVMMU_TCB_STAT            0x28120U

//
// Apple ASC RTKit mailbox offsets relative to AscBase + 0x8000.
//
#define ANS_ASC_MBOX_OFFSET           0x8000U
#define ANS_ASC_MBOX_A2I_CONTROL      0x0110U
#define ANS_ASC_MBOX_I2A_CONTROL      0x0114U
#define ANS_ASC_MBOX_A2I_SEND0        0x0800U
#define ANS_ASC_MBOX_A2I_SEND1        0x0808U
#define ANS_ASC_MBOX_I2A_RECV0        0x0830U
#define ANS_ASC_MBOX_I2A_RECV1        0x0838U
#define ANS_ASC_MBOX_CTRL_FULL        (1U << 16)
#define ANS_ASC_MBOX_CTRL_EMPTY       (1U << 17)

//
// NVMe Admin / NVM opcodes & NVMMU DMA flags.
//
#define ANS_NVME_ADMIN_DELETE_SQ      0x00U
#define ANS_NVME_ADMIN_CREATE_SQ      0x01U
#define ANS_NVME_ADMIN_DELETE_CQ      0x04U
#define ANS_NVME_ADMIN_CREATE_CQ      0x05U
#define ANS_NVME_ADMIN_IDENTIFY       0x06U
#define ANS_NVME_QUEUE_CONTIGUOUS     (1U << 0)

#define ANS_NVME_CMD_FLUSH            0x00U
#define ANS_NVME_CMD_WRITE            0x01U
#define ANS_NVME_CMD_READ             0x02U

#define ANS_NVMMU_TCB_DMA_FROM_DEV    (1U << 0)
#define ANS_NVMMU_TCB_DMA_TO_DEV      (1U << 1)

#define ANS_DEFAULT_BLOCK_SIZE        4096U
#define ANS_PRP_PAGE_SIZE             4096U     // NVMe MPS=0 -> 4 KiB PRP page size
#define ANS_PRP_MAX_LIST_ENTRIES      512U      // 4096 / sizeof(UINT64)
#define ANS_QUEUE_DEPTH               64U
#define ANS_MAX_IO_BLOCKS             32U       // 128 KiB bounce buffer per NVMe I/O chunk
#define ANS_BOUNCE_BYTES              (ANS_MAX_IO_BLOCKS * ANS_DEFAULT_BLOCK_SIZE)
#define ANS_DMA_ALIGN                 0x4000U   // 16 KiB Apple Silicon page alignment
#define ANS_CMD_TIMEOUT_MS            5000U     // 5 s NVMe command timeout for real NAND GC/flush
#define ANS_IO_MAX_RETRIES            2U        // Retry transient non-DNR I/O errors up to 2x

#pragma pack (1)
typedef struct {
  UINT8   Opcode;
  UINT8   Flags;
  UINT8   Tag;
  UINT8   Reserved;
  UINT32  Nsid;
  UINT32  Cdw2;
  UINT32  Cdw3;
  UINT64  Metadata;
  UINT64  Prp1;
  UINT64  Prp2;
  UINT32  Cdw10;
  UINT32  Cdw11;
  UINT32  Cdw12;
  UINT32  Cdw13;
  UINT32  Cdw14;
  UINT32  Cdw15;
} ANS_NVME_COMMAND;

typedef struct {
  UINT64  Result;
  UINT32  Reserved;
  UINT16  Tag;
  UINT16  Status;
} ANS_NVME_COMPLETION;

typedef struct {
  UINT8   Opcode;
  UINT8   DmaFlags;
  UINT8   SlotId;
  UINT8   Unk0;
  UINT32  Len;
  UINT64  Unk1[2];
  UINT64  Prp1;
  UINT64  Prp2;
  UINT64  Unk2[2];
  UINT8   AesIv[8];
  UINT8   AesUnk[64];
} ANS_NVMMU_TCB;

typedef struct {
  VENDOR_DEVICE_PATH        VendorNode;
  EFI_DEVICE_PATH_PROTOCOL  EndNode;
} APPLE_ANS_DEVICE_PATH;
#pragma pack ()

STATIC_ASSERT (sizeof (ANS_NVME_COMMAND) == 64, "ANS_NVME_COMMAND must be 64 bytes");
STATIC_ASSERT (sizeof (ANS_NVME_COMPLETION) == 16, "ANS_NVME_COMPLETION must be 16 bytes");
STATIC_ASSERT (sizeof (ANS_NVMMU_TCB) == 128, "ANS_NVMMU_TCB must be 128 bytes");

typedef struct {
  ANS_NVMMU_TCB        *Tcbs;
  ANS_NVME_COMMAND     *Cmds;
  ANS_NVME_COMPLETION  *Cqes;
  UINTN                TcbsPages;
  UINTN                CmdsPages;
  UINTN                CqesPages;
  UINT64               OutstandingMask;
  UINT8                NextTag;
  UINT8                CqHead;
  UINT8                CqPhase;
  BOOLEAN              IsAdmin;
} ANS_NVME_QUEUE;

typedef struct {
  EFI_HANDLE                Handle;
  EFI_EVENT                 ExitBootServicesEvent;
  EFI_BLOCK_IO_PROTOCOL     BlockIo;
  EFI_BLOCK_IO_MEDIA        Media;
  APPLE_ANS_DEVICE_PATH     DevicePath;
  EFI_PHYSICAL_ADDRESS      NvmeBase;
  UINT64                    NvmeSize;
  EFI_PHYSICAL_ADDRESS      NvmmuBase;
  UINT64                    NvmmuSize;
  EFI_PHYSICAL_ADDRESS      AscBase;
  UINT64                    AscSize;
  BOOLEAN                   IsSplitBar;
  BOOLEAN                   RequiresIoqFixup;
  ANS_NVME_QUEUE            AdminQ;
  ANS_NVME_QUEUE            IoQ;
  UINT8                     *BounceBuf;
  UINTN                     BouncePages;
  UINT64                    *PrpList;
  UINTN                     PrpListPages;
  UINT32                    BlockSize;
  EFI_LBA                   LastBlock;
  BOOLEAN                   HardwareOnline;
} APPLE_ANS_CONTROLLER;

#endif // APPLE_ANS_DXE_H_

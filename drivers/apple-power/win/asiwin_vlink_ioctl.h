/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * AsiWinLink — Wave 1 High-Speed EL2 VLink Kernel Conduit IOCTL Contract
 *
 * Shared between ApplePower.sys (kernel KMDF control device) and
 * C:\AsiWin\AsiWinAgent.exe (user-mode service, Admin/SYSTEM only).
 *
 * Device Path (Win32):  \\.\AsiWinLink
 * NT Device Name:       \Device\AsiWinLink
 * Symbolic Link:        \DosDevices\AsiWinLink
 * Security DACL:        D:P(A;;GA;;;SY)(A;;GA;;;BA)  (SYSTEM + Administrators only)
 *
 * Transport:
 *   Backed by m1n1 EL2 hv_win_vuart.c over USB 2.0 High-Speed CDC-ACM1
 *   (IODEV_USB_VUART / macOS host /dev/cu.usbmodem*3) via SMCCC64 HVC #0:
 *     - WEL2_VLINK_WRITE  (0xC600000C): x1 = guest VA (NonPaged SystemBuffer), x2 = len (<= 16384)
 *     - WEL2_VLINK_READ   (0xC600000D): x1 = guest VA (NonPaged SystemBuffer), x2 = cap (<= 16384)
 *     - WEL2_VLINK_STATUS (0xC600000E): returns 64-bit status in x0:
 *         bits [63:32] = rx_avail (bytes available to read)
 *         bit  0       = ASIWIN_VLINK_STATUS_CAN_WRITE
 *         bit  1       = ASIWIN_VLINK_STATUS_ACTIVE
 *
 * IOCTL Calling Contract (all METHOD_BUFFERED, FILE_ANY_ACCESS, <= 16384 bytes):
 *   1. IOCTL_ASIWIN_VLINK_WRITE  (0x00222200):
 *        Input:  Raw bytes to write, 0 .. ASIWIN_VLINK_MAX_TRANSFER (16384) bytes.
 *        Output: Optional.
 *          - If OutputBufferLength == 0 (lpOutBuffer == NULL):
 *              Writes the entire input buffer (retrying short writes up to a
 *              bounded limit) and completes with STATUS_SUCCESS, Information = 0
 *              (or STATUS_IO_TIMEOUT / STATUS_DEVICE_NOT_READY on failure).
 *          - If OutputBufferLength >= sizeof(uint64_t):
 *              Performs one HVC write, stores uint64_t bytes_written in output
 *              buffer, completes with STATUS_SUCCESS, Information = sizeof(uint64_t).
 *          - If sizeof(uint32_t) <= OutputBufferLength < sizeof(uint64_t):
 *              Performs one HVC write, stores uint32_t bytes_written in output
 *              buffer, completes with STATUS_SUCCESS, Information = sizeof(uint32_t).
 *
 *   2. IOCTL_ASIWIN_VLINK_READ   (0x00222204):
 *        Input:  None (0 bytes).
 *        Output: Caller buffer, 0 .. ASIWIN_VLINK_MAX_TRANSFER (16384) bytes.
 *        Result: Copies up to OutputBufferLength available bytes into the output
 *                buffer and sets Information = bytes_read (0 if no RX data ready).
 *
 *   3. IOCTL_ASIWIN_VLINK_STATUS (0x00222208):
 *        Input:  None (0 bytes).
 *        Output: uint64_t (8 bytes).
 *        Result: Stores raw 64-bit WEL2_VLINK_STATUS value in output buffer and
 *                sets Information = sizeof(uint64_t).
 *                Returns STATUS_NOT_SUPPORTED if EL2 hypervisor lacks VLink HVC.
 */

#ifndef ASIWIN_VLINK_IOCTL_H_
#define ASIWIN_VLINK_IOCTL_H_

#include <stdint.h>

#if defined(_WIN32) && !defined(CTL_CODE)
#include <winioctl.h>
#endif

#ifndef FILE_DEVICE_UNKNOWN
#define FILE_DEVICE_UNKNOWN             0x00000022u
#endif
#ifndef METHOD_BUFFERED
#define METHOD_BUFFERED                 0u
#endif
#ifndef FILE_ANY_ACCESS
#define FILE_ANY_ACCESS                 0u
#endif
#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
    ((((uint32_t)(DeviceType)) << 16) | (((uint32_t)(Access)) << 14) | \
     (((uint32_t)(Function)) << 2) | ((uint32_t)(Method)))
#endif

/* Device paths */
#define ASIWIN_VLINK_DEVICE_PATH_W      L"\\\\.\\AsiWinLink"
#define ASIWIN_VLINK_DEVICE_PATH_A      "\\\\.\\AsiWinLink"
#define ASIWIN_VLINK_NT_DEVICE_NAME     L"\\Device\\AsiWinLink"
#define ASIWIN_VLINK_DOS_DEVICE_NAME    L"\\DosDevices\\AsiWinLink"

/* Strict per-call transfer bound (matches HV_WIN_VLINK_MAX_XFER in m1n1 hv_win_vuart.h) */
#define ASIWIN_VLINK_MAX_TRANSFER       16384u

/* EL2 SMCCC64 VLink & USB-C Hot-Plug Recycle HVC Function IDs */
#define WEL2_VLINK_WRITE_ID             0xC600000CULL
#define WEL2_VLINK_READ_ID              0xC600000DULL
#define WEL2_VLINK_STATUS_ID            0xC600000EULL
#define WEL2_USB_RECYCLE_ID             0xC6000030ULL
#define WEL2_USB_STATUS_ID              0xC6000031ULL

/* Bits in 64-bit status word returned by IOCTL_ASIWIN_VLINK_STATUS */
#define ASIWIN_VLINK_STATUS_CAN_WRITE   (1ULL << 0)
#define ASIWIN_VLINK_STATUS_ACTIVE      (1ULL << 1)
#define ASIWIN_VLINK_STATUS_RX_AVAIL(s) ((uint32_t)(((uint64_t)(s)) >> 32))

/* KMDF Control Device IOCTL Codes */
#define IOCTL_ASIWIN_VLINK_WRITE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x880u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_ASIWIN_VLINK_READ \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x881u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_ASIWIN_VLINK_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x882u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_ASIWIN_USB_HOTPLUG_STATE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x883u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_ASIWIN_USB_RECYCLE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x884u, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* USB-C Hot-Plug Control-Plane ABI (shared with AsiWinAgent.exe & EL2 m1n1) */
#define ASIWIN_USB_MAX_PORTS            2u
#define ASIWIN_USB_HOTPLUG_VERSION      1u
#define ASIWIN_USB_RECYCLE_FORCE_HALT   (1u << 0)

#pragma pack(push, 1)
typedef struct _ASIWIN_USB_PORT_STATE {
    uint32_t port_idx;             /* 0 = Port 0 (XHC0), 1 = Port 1 (XHC1) */
    uint8_t  i2c_addr;             /* 0x38 (Port 0), 0x3F (Port 1), 0 if uninitialized */
    uint8_t  i2c_live;             /* 1 if initialized && !stub_mode */
    uint8_t  plug_present;         /* CD3217 STATUS bit 0 */
    uint8_t  orientation_flipped;  /* CD3217 STATUS bit 4 */
    uint8_t  port_role_src;        /* CD3217 STATUS bit 5 (1=Source/Host) */
    uint8_t  data_role_dfp;        /* CD3217 STATUS bit 6 (1=DFP/Host) */
    uint8_t  recycle_pending;      /* 1 when debounced (>=500ms) host reconnect needs recycle */
    uint8_t  reserved0;
    uint32_t mode_fourcc;          /* e.g. 'APP ', 'DBMa' */
    uint32_t status_raw;           /* CD3217 reg 0x1A */
    uint32_t data_status_raw;      /* CD3217 reg 0x5F */
    uint32_t connect_gen;          /* Monotonic debounced host-connect generation */
    uint32_t disconnect_count;     /* Monotonic PLUG_PRESENT 1->0 count */
    uint32_t recycle_ok_count;     /* Successful recycles acknowledged by ApplePower */
    uint32_t i2c_error_count;      /* I2C read errors */
    uint64_t el2_status;           /* Live result of HVC WEL2_USB_STATUS_ID(port_idx) */
    uint64_t last_change_tick_ms;  /* ms timestamp at last plug edge */
    uint8_t  reserved1[8];         /* Pad to exactly 64 bytes */
} ASIWIN_USB_PORT_STATE;

typedef struct _ASIWIN_USB_HOTPLUG_INFO {
    uint32_t version;              /* 1 */
    uint32_t port_count;           /* 2 */
    uint32_t poll_count;           /* ApplePower UCM poll counter */
    uint32_t reserved;
    ASIWIN_USB_PORT_STATE ports[ASIWIN_USB_MAX_PORTS];
} ASIWIN_USB_HOTPLUG_INFO;         /* Exactly 144 bytes */

typedef struct _ASIWIN_USB_RECYCLE_REQ {
    uint32_t port_idx;             /* 0 or 1 */
    uint32_t flags;                /* bit 0 = force_halt_xhci */
} ASIWIN_USB_RECYCLE_REQ;          /* Exactly 8 bytes */

typedef struct _ASIWIN_USB_RECYCLE_RESP {
    uint64_t hvc_rc;               /* 0 on success, negative/error otherwise */
    uint64_t el2_status_after;     /* WEL2_USB_STATUS_ID(port_idx) after recycle */
    uint32_t recycle_ok_count;     /* Updated ApplePower recycle_ok_count */
    uint32_t reserved;
} ASIWIN_USB_RECYCLE_RESP;         /* Exactly 24 bytes */
#pragma pack(pop)

/* MSVC-safe compile-time ABI size assertions (no bare _Static_assert). */
typedef char asiwin_assert_usb_port_state_size[(sizeof(ASIWIN_USB_PORT_STATE) == 64u) ? 1 : -1];
typedef char asiwin_assert_usb_hotplug_info_size[(sizeof(ASIWIN_USB_HOTPLUG_INFO) == 144u) ? 1 : -1];
typedef char asiwin_assert_usb_recycle_req_size[(sizeof(ASIWIN_USB_RECYCLE_REQ) == 8u) ? 1 : -1];
typedef char asiwin_assert_usb_recycle_resp_size[(sizeof(ASIWIN_USB_RECYCLE_RESP) == 24u) ? 1 : -1];

#endif /* ASIWIN_VLINK_IOCTL_H_ */

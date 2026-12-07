/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * AsiWinAgent — Native Windows 11 ARM64 Host <-> Guest VLink Service & Console Agent
 *
 * Clean, dependency-free Win32 C implementation (compiles with MSVC ARM64 `cl.exe /MT`,
 * linking only kernel32.lib advapi32.lib user32.lib).
 *
 * Transport:
 *   Opens \\.\AsiWinLink (AppleSilicon/AsiWin EL2 VLink kernel driver) using:
 *     IOCTL_ASIWIN_VLINK_WRITE       = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x880, METHOD_BUFFERED, FILE_ANY_ACCESS)
 *     IOCTL_ASIWIN_VLINK_READ        = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x881, METHOD_BUFFERED, FILE_ANY_ACCESS)
 *     IOCTL_ASIWIN_VLINK_STATUS      = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x882, METHOD_BUFFERED, FILE_ANY_ACCESS)
 *     IOCTL_ASIWIN_USB_HOTPLUG_STATE = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x883, METHOD_BUFFERED, FILE_ANY_ACCESS)
 *     IOCTL_ASIWIN_USB_RECYCLE       = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x884, METHOD_BUFFERED, FILE_ANY_ACCESS)
 *
 * Autonomous USB-C Hot-Plug Coordination:
 *   Runs an independent background monitor thread (works in BOTH standalone Windows 11
 *   and tethered debug mode) that polls IOCTL_ASIWIN_USB_HOTPLUG_STATE every 250 ms and
 *   safely coordinates USBXHCI.SYS DevNode quiesce (CM_Query_And_Remove_SubTreeW) ->
 *   EL2 USB2PHY/DWC3 recycle -> USBXHCI.SYS restart (CM_Setup_DevNode) via dynamically
 *   loaded cfgmgr32.dll.
 *
 * Framed Wire Protocol ("VLNK", little-endian):
 *   Offset  Size  Field
 *   0       4     magic       = 0x4B4E4C56 ("VLNK")
 *   4       4     cmd         = VLINK_CMD_* (request) or (0x80000000|cmd) OK / (0xC0000000|cmd) ERR
 *   8       4     seq         = monotonic sequence number (echoed in response)
 *   12      4     payload_len = payload size in bytes (<= VLINK_MAX_PAYLOAD)
 *   16      4     crc32       = IEEE 802.3 CRC-32 over header[0..16) + payload[0..payload_len)
 *   20      N     payload[N]
 *
 * Modes:
 *   AsiWinAgent.exe --install-service [--no-start]
 *       Registers LocalSystem Auto-start service "AsiWinAgent" AND writes
 *       SafeBoot\Minimal\AsiWinAgent + SafeBoot\Network\AsiWinAgent registry keys.
 *   AsiWinAgent.exe --uninstall-service
 *       Stops/deletes service and removes SafeBoot keys.
 *   AsiWinAgent.exe --console [--device \\.\AsiWinLink]
 *       Runs interactively in console mode (ideal for WinPE or manual debugging).
 *   AsiWinAgent.exe --service
 *       Runs as a Win32 Service (also default when launched by SCM).
 *   AsiWinAgent.exe --usb-status [--device \\.\AsiWinLink]
 *       Queries IOCTL_ASIWIN_USB_HOTPLUG_STATE and prints Port 0 & Port 1 status.
 *   AsiWinAgent.exe --recycle-usb <0|1> [--device \\.\AsiWinLink]
 *       Safely quiesces xHCI, recycles EL2 USB PHY+DWC3, and restarts xHCI on demand.
 */

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <winioctl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ============================================================================
 * VLink Device & IOCTL Contract
 * ============================================================================ */

#define ASIWIN_VLINK_DEVICE_PATH    L"\\\\.\\AsiWinLink"
#define ASIWIN_AGENT_SERVICE_NAME   L"AsiWinAgent"
#define ASIWIN_AGENT_DISPLAY_NAME   L"AsiWin Host VLink Agent"
#define ASIWIN_AGENT_DESCRIPTION    L"Bridges live Windows 11 ARM64 commands, file transfers, and diagnostics over EL2 VLink (\\\\.\\AsiWinLink)."
#define ASIWIN_AGENT_VERSION        "1.1.1"

#define IOCTL_ASIWIN_VLINK_WRITE       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x880, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ASIWIN_VLINK_READ        CTL_CODE(FILE_DEVICE_UNKNOWN, 0x881, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ASIWIN_VLINK_STATUS      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x882, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ASIWIN_USB_HOTPLUG_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x883, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ASIWIN_USB_RECYCLE       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x884, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define ASIWIN_USB_MAX_PORTS           2u

/* EL2 USB handoff / xHCI state bit masks (ports[i].el2_status) */
#define ASIWIN_EL2_USB_HANDED_OFF      (1ULL << 0)
#define ASIWIN_EL2_USB_SKIPPED         (1ULL << 1)
#define ASIWIN_EL2_USB_HALTED          (1ULL << 2)
#define ASIWIN_EL2_USB_RUNNING         (1ULL << 3)
#define ASIWIN_EL2_USB_STANDALONE      (1ULL << 4)

#define ASIWIN_USB_RECYCLE_FLAG_FORCE_HALT 0x00000001u

/* ============================================================================
 * "VLNK" Framed Wire Protocol Constants
 * ============================================================================ */

#define VLINK_MAGIC             0x4B4E4C56u /* "VLNK" little-endian */
#define VLINK_HDR_SIZE          20u
#define VLINK_MAX_PAYLOAD       (4u * 1024u * 1024u) /* 4 MiB max payload */
#define VLINK_IOCTL_CHUNK       4096u
#define VLINK_EXEC_MAX_OUTPUT   (2u * 1024u * 1024u) /* 2 MiB stdout+stderr capture cap */
#define VLINK_EXEC_DEFAULT_MS   60000u
#define VLINK_DL_DEFAULT_CHUNK  (256u * 1024u)

#define VLINK_CMD_PING          0x00000001u
#define VLINK_CMD_EXEC          0x00000002u
#define VLINK_CMD_UPLOAD        0x00000003u
#define VLINK_CMD_DOWNLOAD      0x00000004u
#define VLINK_CMD_REBOOT        0x00000005u

#define VLINK_RESP_OK_BIT       0x80000000u
#define VLINK_RESP_ERR_BIT      0xC0000000u

#define VLINK_EXEC_FLAG_TIMEOUT   0x00000001u
#define VLINK_EXEC_FLAG_TRUNCATED 0x00000002u

#define VLINK_UPLOAD_FLAG_APPEND  0x00000001u

#define VLINK_REBOOT_FLAG_FORCE    0x00000001u
#define VLINK_REBOOT_FLAG_POWEROFF 0x00000002u

#pragma pack(push, 1)
typedef struct _VLINK_FRAME_HDR {
    uint32_t magic;
    uint32_t cmd;
    uint32_t seq;
    uint32_t payload_len;
    uint32_t crc32;
} VLINK_FRAME_HDR;

typedef struct _VLINK_STATUS_INFO {
    uint32_t flags;
    uint32_t rx_pending;
    uint32_t tx_free;
    uint32_t link_gen;
} VLINK_STATUS_INFO;

/* Frozen ApplePower 1.0.0.13 USB-C Hot-Plug / Recycle IOCTL ABI */
typedef struct _ASIWIN_USB_PORT_STATE {
    uint32_t port_idx;             /* 0 = Port 0 (XHC0), 1 = Port 1 (XHC1) */
    uint8_t  i2c_addr;
    uint8_t  i2c_live;
    uint8_t  plug_present;
    uint8_t  orientation_flipped;
    uint8_t  port_role_src;
    uint8_t  data_role_dfp;
    uint8_t  recycle_pending;
    uint8_t  reserved0;
    uint32_t mode_fourcc;
    uint32_t status_raw;
    uint32_t data_status_raw;
    uint32_t connect_gen;
    uint32_t disconnect_count;
    uint32_t recycle_ok_count;
    uint32_t i2c_error_count;
    uint64_t el2_status;
    uint64_t last_change_tick_ms;
    uint8_t  reserved1[8];
} ASIWIN_USB_PORT_STATE;           /* Exactly 64 bytes */

typedef struct _ASIWIN_USB_HOTPLUG_INFO {
    uint32_t version;              /* 1 */
    uint32_t port_count;           /* 2 */
    uint32_t poll_count;
    uint32_t reserved;
    ASIWIN_USB_PORT_STATE ports[ASIWIN_USB_MAX_PORTS];
} ASIWIN_USB_HOTPLUG_INFO;         /* Exactly 144 bytes */

typedef struct _ASIWIN_USB_RECYCLE_REQ {
    uint32_t port_idx;
    uint32_t flags;                /* bit 0 = force_halt_xhci */
} ASIWIN_USB_RECYCLE_REQ;          /* Exactly 8 bytes */

typedef struct _ASIWIN_USB_RECYCLE_RESP {
    uint64_t hvc_rc;
    uint64_t el2_status_after;
    uint32_t recycle_ok_count;
    uint32_t reserved;
} ASIWIN_USB_RECYCLE_RESP;         /* Exactly 24 bytes */
#pragma pack(pop)

C_ASSERT(sizeof(ASIWIN_USB_PORT_STATE) == 64);
C_ASSERT(sizeof(ASIWIN_USB_HOTPLUG_INFO) == 144);
C_ASSERT(sizeof(ASIWIN_USB_RECYCLE_REQ) == 8);
C_ASSERT(sizeof(ASIWIN_USB_RECYCLE_RESP) == 24);

/* ============================================================================
 * Global Service / Runtime State
 * ============================================================================ */

static SERVICE_STATUS        g_svc_status;
static SERVICE_STATUS_HANDLE g_svc_status_handle = NULL;
static HANDLE                g_stop_event = NULL;
static volatile LONG         g_running_console = 0;
static wchar_t               g_device_path[260] = ASIWIN_VLINK_DEVICE_PATH;
static uint32_t              g_crc32_table[256];
static int                   g_crc32_inited = 0;

/* ============================================================================
 * IEEE 802.3 CRC-32 (Matches Python zlib.crc32)
 * ============================================================================ */

static void crc32_init_table(void)
{
    uint32_t i, j, c;
    if (g_crc32_inited) {
        return;
    }
    for (i = 0; i < 256u; i++) {
        c = i;
        for (j = 0; j < 8u; j++) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        g_crc32_table[i] = c;
    }
    g_crc32_inited = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    size_t i;
    crc32_init_table();
    crc = ~crc;
    for (i = 0; i < len; i++) {
        crc = g_crc32_table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

static uint32_t crc32_buf(const uint8_t *buf, size_t len)
{
    return crc32_update(0u, buf, len);
}

static uint32_t compute_frame_crc(const VLINK_FRAME_HDR *hdr, const uint8_t *payload)
{
    uint32_t crc = crc32_update(0u, (const uint8_t *)hdr, 16u);
    if (hdr->payload_len > 0u && payload != NULL) {
        crc = crc32_update(crc, payload, hdr->payload_len);
    }
    return crc;
}

/* ============================================================================
 * Logging & Little-Endian Helpers
 * ============================================================================ */

#define ASIWIN_AGENT_LOG_DIR       L"C:\\ProgramData\\AsiWinAgent"
#define ASIWIN_AGENT_LOG_PATH      L"C:\\ProgramData\\AsiWinAgent\\asiwin_agent.log"
#define ASIWIN_AGENT_LOG_MAX_BYTES (256u * 1024u)

static INIT_ONCE        g_log_init_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_log_cs;

static BOOL CALLBACK agent_log_init_cb(PINIT_ONCE init_once, PVOID param, PVOID *ctx)
{
    (void)init_once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_log_cs);
    return TRUE;
}

static void agent_log_append_file(const char *msg)
{
    HANDLE hf;
    LARGE_INTEGER fsize;
    LARGE_INTEGER zero_pos;
    char line[1152];
    int len;
    DWORD written = 0;

    len = _snprintf(line, sizeof(line) - 1, "[%llu ms] [AsiWinAgent] %s\r\n",
                    (unsigned long long)GetTickCount64(), msg);
    if (len <= 0) {
        return;
    }
    line[sizeof(line) - 1] = '\0';
    if ((size_t)len >= sizeof(line)) {
        len = (int)(sizeof(line) - 1);
    }

    hf = CreateFileW(
        ASIWIN_AGENT_LOG_PATH,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (hf == INVALID_HANDLE_VALUE) {
        CreateDirectoryW(ASIWIN_AGENT_LOG_DIR, NULL);
        hf = CreateFileW(
            ASIWIN_AGENT_LOG_PATH,
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            NULL
        );
        if (hf == INVALID_HANDLE_VALUE) {
            return;
        }
    }

    zero_pos.QuadPart = 0;
    if (GetFileSizeEx(hf, &fsize) && fsize.QuadPart >= (LONGLONG)ASIWIN_AGENT_LOG_MAX_BYTES) {
        SetFilePointerEx(hf, zero_pos, NULL, FILE_BEGIN);
        SetEndOfFile(hf);
    } else {
        SetFilePointerEx(hf, zero_pos, NULL, FILE_END);
    }
    WriteFile(hf, line, (DWORD)len, &written, NULL);
    CloseHandle(hf);
}

static void agent_log(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    buf[sizeof(buf) - 1] = '\0';
    va_end(ap);

    InitOnceExecuteOnce(&g_log_init_once, agent_log_init_cb, NULL, NULL);
    EnterCriticalSection(&g_log_cs);

    if (g_running_console) {
        fprintf(stderr, "[AsiWinAgent] %s\n", buf);
        fflush(stderr);
    } else {
        OutputDebugStringA("[AsiWinAgent] ");
        OutputDebugStringA(buf);
        OutputDebugStringA("\n");
    }
    agent_log_append_file(buf);

    LeaveCriticalSection(&g_log_cs);
}

static uint32_t read_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return ((uint64_t)read_le32(p)) | (((uint64_t)read_le32(p + 4)) << 32);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_le64(uint8_t *p, uint64_t v)
{
    write_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    write_le32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFu));
}

static wchar_t *utf8_to_wide_alloc(const char *s, size_t len)
{
    int need;
    wchar_t *out;
    if (len == 0) {
        out = (wchar_t *)calloc(1, sizeof(wchar_t));
        return out;
    }
    need = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    out = (wchar_t *)calloc((size_t)need + 1u, sizeof(wchar_t));
    if (!out) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, 0, s, (int)len, out, need);
    out[need] = L'\0';
    return out;
}

static void json_escape_append(char *dst, size_t dst_cap, size_t *pos, const char *src)
{
    size_t i;
    if (!src) {
        return;
    }
    for (i = 0; src[i] != '\0' && (*pos + 6u) < dst_cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[(*pos)++] = '\\';
            dst[(*pos)++] = (char)c;
        } else if (c == '\n') {
            dst[(*pos)++] = '\\';
            dst[(*pos)++] = 'n';
        } else if (c == '\r') {
            dst[(*pos)++] = '\\';
            dst[(*pos)++] = 'r';
        } else if (c == '\t') {
            dst[(*pos)++] = '\\';
            dst[(*pos)++] = 't';
        } else if (c >= 0x20u && c <= 0x7Eu) {
            dst[(*pos)++] = (char)c;
        }
    }
    dst[*pos] = '\0';
}

/* ============================================================================
 * \\.\AsiWinLink IOCTL Transport Layer (Buffered Stream Reassembly)
 * ============================================================================ */

typedef struct _VLINK_TRANSPORT {
    HANDLE   hdev;
    uint8_t *rx_buf;
    size_t   rx_cap;
    size_t   rx_head;
    size_t   rx_tail;
} VLINK_TRANSPORT;

static int vlink_is_stopping(void)
{
    if (!g_stop_event) {
        return 0;
    }
    return WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0;
}

static int vlink_transport_init(VLINK_TRANSPORT *vt)
{
    memset(vt, 0, sizeof(*vt));
    vt->hdev = INVALID_HANDLE_VALUE;
    vt->rx_cap = 128u * 1024u;
    vt->rx_buf = (uint8_t *)malloc(vt->rx_cap);
    return vt->rx_buf != NULL;
}

static void vlink_transport_close(VLINK_TRANSPORT *vt)
{
    if (vt->hdev != INVALID_HANDLE_VALUE) {
        CloseHandle(vt->hdev);
        vt->hdev = INVALID_HANDLE_VALUE;
    }
    vt->rx_head = 0;
    vt->rx_tail = 0;
}

static void vlink_transport_destroy(VLINK_TRANSPORT *vt)
{
    vlink_transport_close(vt);
    if (vt->rx_buf) {
        free(vt->rx_buf);
        vt->rx_buf = NULL;
    }
}

static HANDLE open_asiwin_link(void)
{
    return CreateFileW(
        g_device_path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
}

static int vlink_transport_open(VLINK_TRANSPORT *vt)
{
    if (vt->hdev != INVALID_HANDLE_VALUE) {
        return 1;
    }
    vt->hdev = open_asiwin_link();
    if (vt->hdev == INVALID_HANDLE_VALUE) {
        return 0;
    }
    vt->rx_head = 0;
    vt->rx_tail = 0;
    agent_log("Opened VLink device successfully.");
    return 1;
}

static int vlink_query_status(VLINK_TRANSPORT *vt, VLINK_STATUS_INFO *out_status)
{
    DWORD bytes_ret = 0;
    memset(out_status, 0, sizeof(*out_status));
    if (vt->hdev == INVALID_HANDLE_VALUE) {
        return 0;
    }
    if (!DeviceIoControl(
            vt->hdev,
            IOCTL_ASIWIN_VLINK_STATUS,
            NULL,
            0,
            out_status,
            (DWORD)sizeof(*out_status),
            &bytes_ret,
            NULL)) {
        return 0;
    }
    return bytes_ret >= sizeof(uint32_t);
}

static int vlink_write_all(VLINK_TRANSPORT *vt, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        DWORD chunk = (DWORD)((len - sent) > VLINK_IOCTL_CHUNK ? VLINK_IOCTL_CHUNK : (len - sent));
        DWORD written = 0;
        if (vlink_is_stopping()) {
            return 0;
        }
        if (!DeviceIoControl(
                vt->hdev,
                IOCTL_ASIWIN_VLINK_WRITE,
                (LPVOID)(data + sent),
                chunk,
                NULL,
                0,
                &written,
                NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_BUSY || err == ERROR_NOT_READY || err == ERROR_IO_PENDING) {
                Sleep(5);
                continue;
            }
            agent_log("IOCTL_ASIWIN_VLINK_WRITE failed (err=%lu)", (unsigned long)err);
            return 0;
        }
        if (written == 0) {
            /* Driver may report 0 bytes written via Information when METHOD_BUFFERED accepts full chunk */
            sent += chunk;
        } else {
            sent += written;
        }
    }
    return 1;
}

static int vlink_rx_refill(VLINK_TRANSPORT *vt)
{
    uint8_t tmp[VLINK_IOCTL_CHUNK];
    DWORD got = 0;
    size_t avail = vt->rx_tail - vt->rx_head;

    if (vt->rx_head > 0) {
        if (avail > 0) {
            memmove(vt->rx_buf, vt->rx_buf + vt->rx_head, avail);
        }
        vt->rx_head = 0;
        vt->rx_tail = avail;
    }

    if (vt->rx_cap - vt->rx_tail < sizeof(tmp)) {
        size_t new_cap = vt->rx_cap * 2u;
        uint8_t *grown = (uint8_t *)realloc(vt->rx_buf, new_cap);
        if (!grown) {
            return -1;
        }
        vt->rx_buf = grown;
        vt->rx_cap = new_cap;
    }

    if (!DeviceIoControl(
            vt->hdev,
            IOCTL_ASIWIN_VLINK_READ,
            NULL,
            0,
            tmp,
            (DWORD)sizeof(tmp),
            &got,
            NULL)) {
        DWORD err = GetLastError();
        if (err == ERROR_NO_MORE_ITEMS || err == ERROR_SEM_TIMEOUT || err == ERROR_TIMEOUT) {
            return 0;
        }
        agent_log("IOCTL_ASIWIN_VLINK_READ failed (err=%lu)", (unsigned long)err);
        return -1;
    }

    if (got > 0) {
        memcpy(vt->rx_buf + vt->rx_tail, tmp, got);
        vt->rx_tail += got;
    }
    return (int)got;
}

static int vlink_read_exact(VLINK_TRANSPORT *vt, uint8_t *dst, size_t need)
{
    size_t copied = 0;
    while (copied < need) {
        size_t avail = vt->rx_tail - vt->rx_head;
        if (avail > 0) {
            size_t take = (need - copied) < avail ? (need - copied) : avail;
            memcpy(dst + copied, vt->rx_buf + vt->rx_head, take);
            vt->rx_head += take;
            copied += take;
            continue;
        }
        if (vlink_is_stopping()) {
            return 0;
        }
        {
            int r = vlink_rx_refill(vt);
            if (r < 0) {
                return 0;
            }
            if (r == 0) {
                Sleep(10);
            }
        }
    }
    return 1;
}

static int vlink_send_frame(
    VLINK_TRANSPORT *vt,
    uint32_t cmd,
    uint32_t seq,
    const uint8_t *payload,
    uint32_t payload_len)
{
    VLINK_FRAME_HDR hdr;
    hdr.magic = VLINK_MAGIC;
    hdr.cmd = cmd;
    hdr.seq = seq;
    hdr.payload_len = payload_len;
    hdr.crc32 = compute_frame_crc(&hdr, payload);

    if (!vlink_write_all(vt, (const uint8_t *)&hdr, sizeof(hdr))) {
        return 0;
    }
    if (payload_len > 0 && payload != NULL) {
        if (!vlink_write_all(vt, payload, payload_len)) {
            return 0;
        }
    }
    return 1;
}

static int vlink_send_error(VLINK_TRANSPORT *vt, uint32_t req_cmd, uint32_t seq, const char *msg)
{
    size_t n = msg ? strlen(msg) : 0u;
    return vlink_send_frame(vt, VLINK_RESP_ERR_BIT | (req_cmd & 0x3FFFFFFFu), seq, (const uint8_t *)msg, (uint32_t)n);
}

/* Synchronize on magic 0x4B4E4C56 ("VLNK") and read one validated frame */
static int vlink_recv_frame(VLINK_TRANSPORT *vt, VLINK_FRAME_HDR *out_hdr, uint8_t **out_payload)
{
    static const uint8_t magic_bytes[4] = { 'V', 'L', 'N', 'K' };
    uint8_t window[4];
    size_t matched = 0;

    *out_payload = NULL;

    /* Scan stream until exact 4-byte "VLNK" magic aligns */
    while (matched < 4u) {
        uint8_t b = 0;
        if (!vlink_read_exact(vt, &b, 1u)) {
            return 0;
        }
        if (b == magic_bytes[matched]) {
            window[matched++] = b;
        } else if (b == magic_bytes[0]) {
            window[0] = b;
            matched = 1u;
        } else {
            matched = 0u;
        }
    }

    memcpy(&out_hdr->magic, window, 4u);
    if (!vlink_read_exact(vt, ((uint8_t *)out_hdr) + 4u, sizeof(*out_hdr) - 4u)) {
        return 0;
    }

    if (out_hdr->payload_len > VLINK_MAX_PAYLOAD) {
        agent_log("Rejecting oversized frame payload_len=%u", out_hdr->payload_len);
        vlink_send_error(vt, out_hdr->cmd, out_hdr->seq, "payload_len exceeds VLINK_MAX_PAYLOAD");
        return 1; /* keep link alive */
    }

    if (out_hdr->payload_len > 0u) {
        uint8_t *buf = (uint8_t *)malloc(out_hdr->payload_len + 1u);
        if (!buf) {
            vlink_send_error(vt, out_hdr->cmd, out_hdr->seq, "out of memory");
            return 0;
        }
        if (!vlink_read_exact(vt, buf, out_hdr->payload_len)) {
            free(buf);
            return 0;
        }
        buf[out_hdr->payload_len] = 0;
        *out_payload = buf;
    }

    {
        uint32_t expected_crc = compute_frame_crc(out_hdr, *out_payload);
        if (expected_crc != out_hdr->crc32) {
            agent_log("CRC mismatch on cmd=0x%x seq=%u (got=0x%08x want=0x%08x)",
                      out_hdr->cmd, out_hdr->seq, out_hdr->crc32, expected_crc);
            if (*out_payload) {
                free(*out_payload);
                *out_payload = NULL;
            }
            vlink_send_error(vt, out_hdr->cmd, out_hdr->seq, "frame CRC-32 mismatch");
            out_hdr->cmd = 0;
            return 1;
        }
    }
    return 1;
}

/* ============================================================================
 * Command Handlers: PING, EXEC, UPLOAD, DOWNLOAD, REBOOT
 * ============================================================================ */

static void read_os_build_string(char *out, size_t cap)
{
    HKEY hkey = NULL;
    char build[64] = "unknown";
    char display_ver[64] = "";
    DWORD ubr = 0;
    DWORD sz;
    DWORD type;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                      0,
                      KEY_READ,
                      &hkey) == ERROR_SUCCESS) {
        sz = (DWORD)sizeof(build);
        RegQueryValueExA(hkey, "CurrentBuildNumber", NULL, &type, (LPBYTE)build, &sz);
        sz = (DWORD)sizeof(display_ver);
        RegQueryValueExA(hkey, "DisplayVersion", NULL, &type, (LPBYTE)display_ver, &sz);
        sz = (DWORD)sizeof(ubr);
        RegQueryValueExA(hkey, "UBR", NULL, &type, (LPBYTE)&ubr, &sz);
        RegCloseKey(hkey);
    }

    if (display_ver[0] != '\0') {
        _snprintf(out, cap - 1, "10.0.%s.%lu (%s)", build, (unsigned long)ubr, display_ver);
    } else {
        _snprintf(out, cap - 1, "10.0.%s.%lu", build, (unsigned long)ubr);
    }
    out[cap - 1] = '\0';
}

static int handle_ping(VLINK_TRANSPORT *vt, uint32_t seq)
{
    char hostname[256] = "UNKNOWN";
    DWORD hn_sz = (DWORD)sizeof(hostname);
    char os_build[128];
    ULONGLONG uptime_ms = GetTickCount64();
    int safeboot = GetSystemMetrics(SM_CLEANBOOT);
    const char *sb_name = (safeboot == 1) ? "minimal" : ((safeboot == 2) ? "network" : "normal");
    VLINK_STATUS_INFO st;
    int has_st = vlink_query_status(vt, &st);
    char json[1024];
    char esc_host[512];
    char esc_os[256];
    size_t pos_h = 0, pos_o = 0;
    int len;

    if (!GetComputerNameExA(ComputerNameDnsHostname, hostname, &hn_sz)) {
        hn_sz = (DWORD)sizeof(hostname);
        GetComputerNameA(hostname, &hn_sz);
    }
    read_os_build_string(os_build, sizeof(os_build));

    esc_host[0] = '\0';
    esc_os[0] = '\0';
    json_escape_append(esc_host, sizeof(esc_host), &pos_h, hostname);
    json_escape_append(esc_os, sizeof(esc_os), &pos_o, os_build);

    len = _snprintf(
        json,
        sizeof(json) - 1,
        "{\"hostname\":\"%s\",\"os_build\":\"%s\",\"uptime_ms\":%llu,"
        "\"safeboot\":%d,\"safeboot_name\":\"%s\",\"agent_version\":\"%s\","
        "\"arch\":\"ARM64\",\"vlink_status_ok\":%s,\"vlink_flags\":%u}",
        esc_host,
        esc_os,
        (unsigned long long)uptime_ms,
        safeboot,
        sb_name,
        ASIWIN_AGENT_VERSION,
        has_st ? "true" : "false",
        has_st ? st.flags : 0u
    );
    if (len < 0) {
        return vlink_send_error(vt, VLINK_CMD_PING, seq, "failed formatting PING JSON");
    }
    return vlink_send_frame(vt, VLINK_RESP_OK_BIT | VLINK_CMD_PING, seq, (const uint8_t *)json, (uint32_t)len);
}

static int handle_exec(VLINK_TRANSPORT *vt, uint32_t seq, const uint8_t *payload, uint32_t payload_len)
{
    uint32_t timeout_ms;
    uint32_t cmd_len;
    wchar_t *wcmd = NULL;
    wchar_t *full_cmd = NULL;
    SECURITY_ATTRIBUTES sa;
    HANDLE h_read = NULL, h_write = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    uint8_t *out_buf = NULL;
    size_t out_cap = 65536u;
    size_t out_len = 0;
    uint32_t flags = 0;
    DWORD exit_code = 0xFFFFFFFFu;
    ULONGLONG start_ms;

    if (payload_len < 8u || payload == NULL) {
        return vlink_send_error(vt, VLINK_CMD_EXEC, seq, "EXEC payload too short");
    }
    timeout_ms = read_le32(payload + 0);
    cmd_len = read_le32(payload + 4);
    if (timeout_ms == 0u) {
        timeout_ms = VLINK_EXEC_DEFAULT_MS;
    }
    if (8u + cmd_len > payload_len || cmd_len == 0u) {
        return vlink_send_error(vt, VLINK_CMD_EXEC, seq, "EXEC invalid cmd_len");
    }

    wcmd = utf8_to_wide_alloc((const char *)(payload + 8), cmd_len);
    if (!wcmd) {
        return vlink_send_error(vt, VLINK_CMD_EXEC, seq, "EXEC UTF-8 conversion failed");
    }

    {
        size_t full_chars = wcslen(wcmd) + 32u;
        full_cmd = (wchar_t *)calloc(full_chars, sizeof(wchar_t));
        if (!full_cmd) {
            free(wcmd);
            return vlink_send_error(vt, VLINK_CMD_EXEC, seq, "out of memory");
        }
        _snwprintf(full_cmd, full_chars - 1, L"cmd.exe /c %s", wcmd);
        free(wcmd);
        wcmd = NULL;
    }

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) {
        free(full_cmd);
        return vlink_send_error(vt, VLINK_CMD_EXEC, seq, "CreatePipe failed");
    }
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = h_write;
    si.hStdError = h_write;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    if (!CreateProcessW(
            NULL,
            full_cmd,
            NULL,
            NULL,
            TRUE,
            CREATE_NO_WINDOW,
            NULL,
            NULL,
            &si,
            &pi)) {
        DWORD err = GetLastError();
        char emsg[128];
        CloseHandle(h_read);
        CloseHandle(h_write);
        free(full_cmd);
        _snprintf(emsg, sizeof(emsg) - 1, "CreateProcessW failed (err=%lu)", (unsigned long)err);
        return vlink_send_error(vt, VLINK_CMD_EXEC, seq, emsg);
    }

    /* Close parent's copy of write end so ReadFile/PeekNamedPipe sees EOF when child exits */
    CloseHandle(h_write);
    h_write = NULL;
    free(full_cmd);
    full_cmd = NULL;

    out_buf = (uint8_t *)malloc(12u + out_cap);
    if (!out_buf) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(h_read);
        return vlink_send_error(vt, VLINK_CMD_EXEC, seq, "out of memory for exec output");
    }

    start_ms = GetTickCount64();
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(h_read, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            uint8_t chunk[4096];
            DWORD to_read = avail > sizeof(chunk) ? (DWORD)sizeof(chunk) : avail;
            DWORD got = 0;
            if (ReadFile(h_read, chunk, to_read, &got, NULL) && got > 0) {
                if (out_len < VLINK_EXEC_MAX_OUTPUT) {
                    size_t take = got;
                    if (out_len + take > VLINK_EXEC_MAX_OUTPUT) {
                        take = VLINK_EXEC_MAX_OUTPUT - out_len;
                        flags |= VLINK_EXEC_FLAG_TRUNCATED;
                    }
                    if (out_len + take > out_cap) {
                        size_t new_cap = out_cap * 2u;
                        while (new_cap < out_len + take) {
                            new_cap *= 2u;
                        }
                        if (new_cap > VLINK_EXEC_MAX_OUTPUT) {
                            new_cap = VLINK_EXEC_MAX_OUTPUT;
                        }
                        {
                            uint8_t *grown = (uint8_t *)realloc(out_buf, 12u + new_cap);
                            if (grown) {
                                out_buf = grown;
                                out_cap = new_cap;
                            } else {
                                flags |= VLINK_EXEC_FLAG_TRUNCATED;
                                take = 0;
                            }
                        }
                    }
                    if (take > 0) {
                        memcpy(out_buf + 12u + out_len, chunk, take);
                        out_len += take;
                    }
                } else {
                    flags |= VLINK_EXEC_FLAG_TRUNCATED;
                }
            }
            continue;
        }

        if (WaitForSingleObject(pi.hProcess, 15) == WAIT_OBJECT_0) {
            /* Drain any remaining bytes buffered in pipe */
            while (PeekNamedPipe(h_read, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                uint8_t chunk[4096];
                DWORD got = 0;
                if (!ReadFile(h_read, chunk, sizeof(chunk), &got, NULL) || got == 0) {
                    break;
                }
                if (out_len < VLINK_EXEC_MAX_OUTPUT) {
                    size_t take = got;
                    if (out_len + take > VLINK_EXEC_MAX_OUTPUT) {
                        take = VLINK_EXEC_MAX_OUTPUT - out_len;
                        flags |= VLINK_EXEC_FLAG_TRUNCATED;
                    }
                    if (out_len + take > out_cap) {
                        size_t new_cap = out_len + take;
                        uint8_t *grown = (uint8_t *)realloc(out_buf, 12u + new_cap);
                        if (grown) {
                            out_buf = grown;
                            out_cap = new_cap;
                        } else {
                            flags |= VLINK_EXEC_FLAG_TRUNCATED;
                            break;
                        }
                    }
                    memcpy(out_buf + 12u + out_len, chunk, take);
                    out_len += take;
                } else {
                    flags |= VLINK_EXEC_FLAG_TRUNCATED;
                }
            }
            GetExitCodeProcess(pi.hProcess, &exit_code);
            break;
        }

        if ((GetTickCount64() - start_ms) >= (ULONGLONG)timeout_ms) {
            flags |= VLINK_EXEC_FLAG_TIMEOUT;
            TerminateProcess(pi.hProcess, 0xFFFFFFFFu);
            WaitForSingleObject(pi.hProcess, 1000);
            exit_code = 0xFFFFFFFFu;
            break;
        }
    }

    CloseHandle(h_read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    write_le32(out_buf + 0, (uint32_t)exit_code);
    write_le32(out_buf + 4, flags);
    write_le32(out_buf + 8, (uint32_t)out_len);

    {
        int ok = vlink_send_frame(vt, VLINK_RESP_OK_BIT | VLINK_CMD_EXEC, seq, out_buf, (uint32_t)(12u + out_len));
        free(out_buf);
        return ok;
    }
}

static void ensure_parent_dirs_wide(const wchar_t *full_path)
{
    wchar_t tmp[MAX_PATH * 2];
    size_t i, len;
    wcsncpy(tmp, full_path, (sizeof(tmp) / sizeof(tmp[0])) - 1);
    tmp[(sizeof(tmp) / sizeof(tmp[0])) - 1] = L'\0';
    len = wcslen(tmp);
    for (i = 0; i < len; i++) {
        if (tmp[i] == L'/') {
            tmp[i] = L'\\';
        }
    }
    for (i = 3; i < len; i++) {
        if (tmp[i] == L'\\') {
            tmp[i] = L'\0';
            CreateDirectoryW(tmp, NULL);
            tmp[i] = L'\\';
        }
    }
}

static int handle_upload(VLINK_TRANSPORT *vt, uint32_t seq, const uint8_t *payload, uint32_t payload_len)
{
    uint32_t flags, expected_crc, path_len, data_len;
    const uint8_t *data_ptr;
    uint32_t actual_crc;
    wchar_t *wpath = NULL;
    HANDLE hf = INVALID_HANDLE_VALUE;
    DWORD written = 0;
    DWORD disp;
    uint8_t resp[12];

    if (payload_len < 16u || payload == NULL) {
        return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, "UPLOAD payload too short");
    }
    flags = read_le32(payload + 0);
    expected_crc = read_le32(payload + 4);
    path_len = read_le32(payload + 8);
    data_len = read_le32(payload + 12);

    if (path_len == 0u || (uint64_t)16u + path_len + data_len > payload_len) {
        return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, "UPLOAD length fields out of bounds");
    }
    data_ptr = payload + 16u + path_len;
    actual_crc = crc32_buf(data_ptr, data_len);
    if (actual_crc != expected_crc) {
        char emsg[128];
        _snprintf(emsg, sizeof(emsg) - 1,
                  "UPLOAD data CRC-32 mismatch (got=0x%08x want=0x%08x)", actual_crc, expected_crc);
        return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, emsg);
    }

    wpath = utf8_to_wide_alloc((const char *)(payload + 16u), path_len);
    if (!wpath) {
        return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, "UPLOAD path UTF-8 decode failed");
    }

    ensure_parent_dirs_wide(wpath);
    disp = (flags & VLINK_UPLOAD_FLAG_APPEND) ? OPEN_ALWAYS : CREATE_ALWAYS;
    hf = CreateFileW(
        wpath,
        GENERIC_WRITE | GENERIC_READ,
        FILE_SHARE_READ,
        NULL,
        disp,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    free(wpath);
    wpath = NULL;

    if (hf == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        char emsg[128];
        _snprintf(emsg, sizeof(emsg) - 1, "CreateFileW failed (err=%lu)", (unsigned long)err);
        return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, emsg);
    }

    {
        LARGE_INTEGER write_start;
        write_start.QuadPart = 0;
        if (flags & VLINK_UPLOAD_FLAG_APPEND) {
            SetFilePointerEx(hf, write_start, &write_start, FILE_END);
        }

        if (data_len > 0u) {
            if (!WriteFile(hf, data_ptr, data_len, &written, NULL) || written != data_len) {
                DWORD err = GetLastError();
                char emsg[128];
                CloseHandle(hf);
                _snprintf(emsg, sizeof(emsg) - 1, "WriteFile failed (err=%lu)", (unsigned long)err);
                return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, emsg);
            }
        }
        FlushFileBuffers(hf);

        /* Read back written slice from disk and verify CRC-32 matches */
        {
            uint32_t disk_crc = 0u;
            if (data_len > 0u) {
                uint8_t *verify_buf = (uint8_t *)malloc(data_len);
                DWORD rb = 0;
                if (verify_buf) {
                    SetFilePointerEx(hf, write_start, NULL, FILE_BEGIN);
                    if (ReadFile(hf, verify_buf, data_len, &rb, NULL) && rb == data_len) {
                        disk_crc = crc32_buf(verify_buf, data_len);
                    }
                    free(verify_buf);
                } else {
                    disk_crc = actual_crc;
                }
            }
            CloseHandle(hf);

            if (disk_crc != expected_crc) {
                return vlink_send_error(vt, VLINK_CMD_UPLOAD, seq, "UPLOAD read-back CRC-32 verification failed");
            }
            write_le32(resp + 0, written);
            write_le32(resp + 4, disk_crc);
            write_le32(resp + 8, 0u);
            return vlink_send_frame(vt, VLINK_RESP_OK_BIT | VLINK_CMD_UPLOAD, seq, resp, sizeof(resp));
        }
    }
}

static int handle_download(VLINK_TRANSPORT *vt, uint32_t seq, const uint8_t *payload, uint32_t payload_len)
{
    uint64_t offset;
    uint32_t max_bytes, path_len;
    wchar_t *wpath = NULL;
    HANDLE hf = INVALID_HANDLE_VALUE;
    LARGE_INTEGER fsize, seek_pos;
    uint32_t to_read;
    uint8_t *resp = NULL;
    DWORD got = 0;
    uint32_t data_crc;

    if (payload_len < 16u || payload == NULL) {
        return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, "DOWNLOAD payload too short");
    }
    offset = read_le64(payload + 0);
    max_bytes = read_le32(payload + 8);
    path_len = read_le32(payload + 12);

    if (path_len == 0u || 16u + path_len > payload_len) {
        return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, "DOWNLOAD invalid path_len");
    }
    if (max_bytes == 0u || max_bytes > (VLINK_MAX_PAYLOAD - 24u)) {
        max_bytes = VLINK_DL_DEFAULT_CHUNK;
    }

    wpath = utf8_to_wide_alloc((const char *)(payload + 16u), path_len);
    if (!wpath) {
        return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, "DOWNLOAD path UTF-8 decode failed");
    }

    hf = CreateFileW(
        wpath,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    free(wpath);
    wpath = NULL;

    if (hf == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        char emsg[128];
        _snprintf(emsg, sizeof(emsg) - 1, "CreateFileW(read) failed (err=%lu)", (unsigned long)err);
        return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, emsg);
    }

    if (!GetFileSizeEx(hf, &fsize)) {
        CloseHandle(hf);
        return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, "GetFileSizeEx failed");
    }

    if (offset >= (uint64_t)fsize.QuadPart) {
        to_read = 0u;
    } else {
        uint64_t rem = (uint64_t)fsize.QuadPart - offset;
        to_read = (rem > max_bytes) ? max_bytes : (uint32_t)rem;
    }

    resp = (uint8_t *)malloc(24u + to_read);
    if (!resp) {
        CloseHandle(hf);
        return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, "out of memory");
    }

    if (to_read > 0u) {
        seek_pos.QuadPart = (LONGLONG)offset;
        if (!SetFilePointerEx(hf, seek_pos, NULL, FILE_BEGIN) ||
            !ReadFile(hf, resp + 24u, to_read, &got, NULL)) {
            DWORD err = GetLastError();
            char emsg[128];
            free(resp);
            CloseHandle(hf);
            _snprintf(emsg, sizeof(emsg) - 1, "ReadFile failed (err=%lu)", (unsigned long)err);
            return vlink_send_error(vt, VLINK_CMD_DOWNLOAD, seq, emsg);
        }
    }
    CloseHandle(hf);

    data_crc = crc32_buf(resp + 24u, got);
    write_le64(resp + 0, (uint64_t)fsize.QuadPart);
    write_le64(resp + 8, offset);
    write_le32(resp + 16, got);
    write_le32(resp + 20, data_crc);

    {
        int ok = vlink_send_frame(vt, VLINK_RESP_OK_BIT | VLINK_CMD_DOWNLOAD, seq, resp, 24u + got);
        free(resp);
        return ok;
    }
}

static int enable_shutdown_privilege(void)
{
    HANDLE htok = NULL;
    TOKEN_PRIVILEGES tp;
    BOOL ok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &htok)) {
        return 0;
    }
    if (!LookupPrivilegeValueW(NULL, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) {
        CloseHandle(htok);
        return 0;
    }
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ok = AdjustTokenPrivileges(htok, FALSE, &tp, 0, NULL, NULL);
    CloseHandle(htok);
    return ok && (GetLastError() == ERROR_SUCCESS);
}

static int handle_reboot(VLINK_TRANSPORT *vt, uint32_t seq, const uint8_t *payload, uint32_t payload_len)
{
    uint32_t flags = 0u;
    uint32_t delay_sec = 1u;
    BOOL force;
    BOOL reboot;
    const char *ack = "{\"rebooting\":true}";

    if (payload_len >= 4u && payload != NULL) {
        flags = read_le32(payload + 0);
    }
    if (payload_len >= 8u && payload != NULL) {
        delay_sec = read_le32(payload + 4);
    }
    force = (flags & VLINK_REBOOT_FLAG_FORCE) ? TRUE : FALSE;
    reboot = (flags & VLINK_REBOOT_FLAG_POWEROFF) ? FALSE : TRUE;

    enable_shutdown_privilege();
    /* Acknowledge BEFORE initiating shutdown so host receives clean reply */
    vlink_send_frame(vt, VLINK_RESP_OK_BIT | VLINK_CMD_REBOOT, seq, (const uint8_t *)ack, (uint32_t)strlen(ack));
    Sleep(150);

    if (!InitiateSystemShutdownExW(
            NULL,
            L"AsiWinAgent host-requested reboot",
            delay_sec,
            force,
            reboot,
            SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_MAINTENANCE)) {
        UINT ew_flags = reboot ? EWX_REBOOT : EWX_POWEROFF;
        if (force) {
            ew_flags |= EWX_FORCEIFHUNG;
        }
        ExitWindowsEx(ew_flags, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_MAINTENANCE);
    }
    return 1;
}

/* ============================================================================
 * Main VLink Dispatch Loop
 * ============================================================================ */

static void run_vlink_loop(void)
{
    VLINK_TRANSPORT vt;
    if (!vlink_transport_init(&vt)) {
        agent_log("Failed to allocate VLink transport RX buffer.");
        return;
    }

    while (!vlink_is_stopping()) {
        if (!vlink_transport_open(&vt)) {
            Sleep(500);
            continue;
        }

        while (!vlink_is_stopping()) {
            VLINK_FRAME_HDR hdr;
            uint8_t *payload = NULL;
            int ok;

            memset(&hdr, 0, sizeof(hdr));
            if (!vlink_recv_frame(&vt, &hdr, &payload)) {
                agent_log("VLink read disconnected; reconnecting...");
                vlink_transport_close(&vt);
                Sleep(500);
                break;
            }

            if (hdr.cmd == 0u) {
                /* Frame rejected with error reply already sent */
                if (payload) {
                    free(payload);
                }
                continue;
            }

            switch (hdr.cmd) {
                case VLINK_CMD_PING:
                    ok = handle_ping(&vt, hdr.seq);
                    break;
                case VLINK_CMD_EXEC:
                    ok = handle_exec(&vt, hdr.seq, payload, hdr.payload_len);
                    break;
                case VLINK_CMD_UPLOAD:
                    ok = handle_upload(&vt, hdr.seq, payload, hdr.payload_len);
                    break;
                case VLINK_CMD_DOWNLOAD:
                    ok = handle_download(&vt, hdr.seq, payload, hdr.payload_len);
                    break;
                case VLINK_CMD_REBOOT:
                    ok = handle_reboot(&vt, hdr.seq, payload, hdr.payload_len);
                    break;
                default:
                    ok = vlink_send_error(&vt, hdr.cmd, hdr.seq, "unknown VLink command");
                    break;
            }

            if (payload) {
                free(payload);
            }
            if (!ok) {
                agent_log("VLink write error; reconnecting...");
                vlink_transport_close(&vt);
                Sleep(500);
                break;
            }
        }
    }

    vlink_transport_destroy(&vt);
}

/* ============================================================================
 * USB-C Hot-Plug & xHCI Coordination (cfgmgr32.dll Dynamic + EL2 IOCTLs)
 * ============================================================================ */

#ifndef CR_SUCCESS
typedef DWORD    CONFIGRET;
typedef DWORD    DEVINST;
typedef DEVINST *PDEVINST;
typedef WCHAR   *DEVINSTID_W;
typedef ULONG    PNP_VETO_TYPE;
typedef ULONG   *PPNP_VETO_TYPE;

#define CR_SUCCESS                     0x00000000u
#define CR_NO_SUCH_DEVNODE             0x0000000Du
#define CR_REMOVE_VETOED               0x00000017u
#define CR_BUFFER_SMALL                0x0000001Au
#define CR_NOT_DISABLEABLE             0x00000028u
#define CM_LOCATE_DEVNODE_NORMAL       0x00000000u
#define CM_LOCATE_DEVNODE_PHANTOM      0x00000001u
#define CM_DISABLE_POLITE              0x00000000u
#define CM_DISABLE_UI_NOT_OK           0x00000004u
#define CM_REMOVE_NO_RESTART           0x00000002u
#define CM_SETUP_DEVNODE_READY         0x00000000u
#define CM_GETIDLIST_FILTER_NONE       0x00000000u
#define CM_GETIDLIST_FILTER_ENUMERATOR 0x00000001u
#define CM_REENUMERATE_NORMAL          0x00000000u
#define CM_REENUMERATE_SYNCHRONOUS     0x00000001u
#define DN_STARTED                     0x00000008u
#define DN_HAS_PROBLEM                 0x00000400u
#endif

typedef CONFIGRET (WINAPI *PFN_CM_Locate_DevNodeW)(
    PDEVINST pdnDevInst,
    DEVINSTID_W pDeviceID,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Get_Parent)(
    PDEVINST pdnDevInst,
    DEVINST dnDevInst,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Query_And_Remove_SubTreeW)(
    DEVINST dnAncestor,
    PPNP_VETO_TYPE pVetoType,
    LPWSTR pszVetoName,
    ULONG ulNameLength,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Setup_DevNode)(
    DEVINST dnDevInst,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Disable_DevNode)(
    DEVINST dnDevInst,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Enable_DevNode)(
    DEVINST dnDevInst,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Get_DevNode_Status)(
    PULONG pulStatus,
    PULONG pulProblemNumber,
    DEVINST dnDevInst,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Get_Device_ID_List_SizeW)(
    PULONG pulLen,
    PCWSTR pszFilter,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Get_Device_ID_ListW)(
    PCWSTR pszFilter,
    PWSTR Buffer,
    ULONG BufferLen,
    ULONG ulFlags
);
typedef CONFIGRET (WINAPI *PFN_CM_Reenumerate_DevNode)(
    DEVINST dnDevInst,
    ULONG ulFlags
);

typedef struct _CFGMGR32_API {
    HMODULE                          hmod;
    PFN_CM_Locate_DevNodeW           LocateDevNodeW;
    PFN_CM_Get_Parent                GetParent;
    PFN_CM_Query_And_Remove_SubTreeW QueryAndRemoveSubTreeW;
    PFN_CM_Setup_DevNode             SetupDevNode;
    PFN_CM_Disable_DevNode           DisableDevNode;
    PFN_CM_Enable_DevNode            EnableDevNode;
    PFN_CM_Get_DevNode_Status        GetDevNodeStatus;
    PFN_CM_Get_Device_ID_List_SizeW  GetDeviceIdListSizeW;
    PFN_CM_Get_Device_ID_ListW       GetDeviceIdListW;
    PFN_CM_Reenumerate_DevNode       ReenumerateDevNode;
    int                              loaded;
} CFGMGR32_API;

static INIT_ONCE    g_cm_init_once = INIT_ONCE_STATIC_INIT;
static CFGMGR32_API g_cm;

static BOOL CALLBACK cfgmgr32_init_once_cb(PINIT_ONCE init_once, PVOID param, PVOID *ctx)
{
    HMODULE h;
    (void)init_once;
    (void)param;
    (void)ctx;

    memset(&g_cm, 0, sizeof(g_cm));
    h = LoadLibraryW(L"cfgmgr32.dll");
    if (!h) {
        agent_log("LoadLibraryW(cfgmgr32.dll) failed (err=%lu)", (unsigned long)GetLastError());
        return TRUE;
    }

    g_cm.hmod                   = h;
    g_cm.LocateDevNodeW         = (PFN_CM_Locate_DevNodeW)GetProcAddress(h, "CM_Locate_DevNodeW");
    g_cm.GetParent              = (PFN_CM_Get_Parent)GetProcAddress(h, "CM_Get_Parent");
    g_cm.QueryAndRemoveSubTreeW = (PFN_CM_Query_And_Remove_SubTreeW)GetProcAddress(h, "CM_Query_And_Remove_SubTreeW");
    g_cm.SetupDevNode           = (PFN_CM_Setup_DevNode)GetProcAddress(h, "CM_Setup_DevNode");
    g_cm.DisableDevNode         = (PFN_CM_Disable_DevNode)GetProcAddress(h, "CM_Disable_DevNode");
    g_cm.EnableDevNode          = (PFN_CM_Enable_DevNode)GetProcAddress(h, "CM_Enable_DevNode");
    g_cm.GetDevNodeStatus       = (PFN_CM_Get_DevNode_Status)GetProcAddress(h, "CM_Get_DevNode_Status");
    g_cm.GetDeviceIdListSizeW   = (PFN_CM_Get_Device_ID_List_SizeW)GetProcAddress(h, "CM_Get_Device_ID_List_SizeW");
    g_cm.GetDeviceIdListW       = (PFN_CM_Get_Device_ID_ListW)GetProcAddress(h, "CM_Get_Device_ID_ListW");
    g_cm.ReenumerateDevNode     = (PFN_CM_Reenumerate_DevNode)GetProcAddress(h, "CM_Reenumerate_DevNode");

    if (!g_cm.LocateDevNodeW ||
        !g_cm.QueryAndRemoveSubTreeW ||
        !g_cm.SetupDevNode ||
        !g_cm.DisableDevNode ||
        !g_cm.EnableDevNode ||
        !g_cm.GetDevNodeStatus ||
        !g_cm.GetDeviceIdListSizeW ||
        !g_cm.GetDeviceIdListW) {
        agent_log("cfgmgr32.dll missing required CM_* exports.");
        FreeLibrary(h);
        memset(&g_cm, 0, sizeof(g_cm));
        return TRUE;
    }

    g_cm.loaded = 1;
    return TRUE;
}

static int cfgmgr32_ensure_loaded(void)
{
    InitOnceExecuteOnce(&g_cm_init_once, cfgmgr32_init_once_cb, NULL, NULL);
    return g_cm.loaded;
}

static wchar_t wch_ascii_lower(wchar_t c)
{
    if (c >= L'A' && c <= L'Z') {
        return (wchar_t)(c + (L'a' - L'A'));
    }
    return c;
}

static int wcs_icontains(const wchar_t *haystack, const wchar_t *needle)
{
    size_t i;
    size_t nlen;
    if (!haystack || !needle || needle[0] == L'\0') {
        return 0;
    }
    nlen = wcslen(needle);
    for (; *haystack != L'\0'; haystack++) {
        for (i = 0; i < nlen; i++) {
            if (haystack[i] == L'\0') {
                return 0;
            }
            if (wch_ascii_lower(haystack[i]) != wch_ascii_lower(needle[i])) {
                break;
            }
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static void wide_to_ascii_copy(const wchar_t *src, char *dst, size_t dst_cap)
{
    size_t i = 0;
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (src[i] != L'\0' && (i + 1u) < dst_cap) {
        wchar_t c = src[i];
        dst[i] = (c >= 0x20 && c <= 0x7E) ? (char)c : '?';
        i++;
    }
    dst[i] = '\0';
}

static int xhci_instance_matches_port(const wchar_t *dev_id, uint32_t port_idx)
{
    const wchar_t *tail;
    wchar_t uid_str[16];
    size_t uid_len;

    if (!dev_id || !wcs_icontains(dev_id, L"PNP0D10")) {
        return 0;
    }
    tail = wcsrchr(dev_id, L'\\');
    if (!tail || tail[1] == L'\0') {
        return 0;
    }
    tail++;

    _snwprintf(uid_str, (sizeof(uid_str) / sizeof(uid_str[0])) - 1, L"%u", (unsigned)port_idx);
    uid_str[(sizeof(uid_str) / sizeof(uid_str[0])) - 1] = L'\0';
    uid_len = wcslen(uid_str);

    if (_wcsicmp(tail, uid_str) == 0) {
        return 1;
    }
    if (_wcsnicmp(tail, uid_str, uid_len) == 0 && tail[uid_len] == L'&') {
        return 1;
    }
    return 0;
}

static int scan_enumerator_for_xhci(
    const wchar_t *filter,
    uint32_t port_idx,
    DEVINST *out_inst,
    wchar_t *out_id,
    size_t out_cap,
    int *has_phantom,
    DEVINST *phantom_inst,
    wchar_t *phantom_id,
    size_t phantom_cap)
{
    ULONG list_chars = 0;
    ULONG alloc_chars;
    wchar_t *buf = NULL;
    const wchar_t *p;
    CONFIGRET cr;

    cr = g_cm.GetDeviceIdListSizeW(&list_chars, filter, CM_GETIDLIST_FILTER_ENUMERATOR);
    if (cr != CR_SUCCESS || list_chars <= 1u) {
        return 0;
    }

    alloc_chars = list_chars + 64u;
    buf = (wchar_t *)calloc((size_t)alloc_chars + 2u, sizeof(wchar_t));
    if (!buf) {
        return 0;
    }

    cr = g_cm.GetDeviceIdListW(filter, buf, alloc_chars, CM_GETIDLIST_FILTER_ENUMERATOR);
    if (cr != CR_SUCCESS) {
        free(buf);
        return 0;
    }

    for (p = buf; p[0] != L'\0'; p += wcslen(p) + 1u) {
        wchar_t candidate[256];
        DEVINST inst = 0;

        if (!xhci_instance_matches_port(p, port_idx)) {
            continue;
        }

        wcsncpy(candidate, p, (sizeof(candidate) / sizeof(candidate[0])) - 1);
        candidate[(sizeof(candidate) / sizeof(candidate[0])) - 1] = L'\0';

        if (g_cm.LocateDevNodeW(&inst, candidate, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
            *out_inst = inst;
            if (out_id && out_cap > 0u) {
                wcsncpy(out_id, candidate, out_cap - 1u);
                out_id[out_cap - 1u] = L'\0';
            }
            free(buf);
            return 1;
        }

        if (has_phantom && !(*has_phantom) &&
            g_cm.LocateDevNodeW(&inst, candidate, CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS) {
            *has_phantom = 1;
            if (phantom_inst) {
                *phantom_inst = inst;
            }
            if (phantom_id && phantom_cap > 0u) {
                wcsncpy(phantom_id, candidate, phantom_cap - 1u);
                phantom_id[phantom_cap - 1u] = L'\0';
            }
        }
    }

    free(buf);
    return 0;
}

static int find_xhci_devnode(uint32_t port_idx, DEVINST *out_inst, wchar_t *out_id, size_t out_cap)
{
    wchar_t direct_id[64];
    DEVINST inst = 0;
    int has_phantom = 0;
    DEVINST phantom_inst = 0;
    wchar_t phantom_id[256];

    if (!out_inst || port_idx >= ASIWIN_USB_MAX_PORTS) {
        return 0;
    }
    *out_inst = 0;
    if (out_id && out_cap > 0u) {
        out_id[0] = L'\0';
    }
    phantom_id[0] = L'\0';

    if (!cfgmgr32_ensure_loaded()) {
        return 0;
    }

    /* Fast path: direct ACPI\PNP0D10\<port_idx> lookup (present DevNode) */
    _snwprintf(direct_id, (sizeof(direct_id) / sizeof(direct_id[0])) - 1,
               L"ACPI\\PNP0D10\\%u", (unsigned)port_idx);
    direct_id[(sizeof(direct_id) / sizeof(direct_id[0])) - 1] = L'\0';

    if (g_cm.LocateDevNodeW(&inst, direct_id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        *out_inst = inst;
        if (out_id && out_cap > 0u) {
            wcsncpy(out_id, direct_id, out_cap - 1u);
            out_id[out_cap - 1u] = L'\0';
        }
        return 1;
    }

    /* Enumerator scan 1: ACPI\PNP0D10 instances */
    if (scan_enumerator_for_xhci(L"ACPI\\PNP0D10", port_idx, out_inst, out_id, out_cap,
                                 &has_phantom, &phantom_inst, phantom_id,
                                 sizeof(phantom_id) / sizeof(phantom_id[0]))) {
        return 1;
    }

    /* Enumerator scan 2: broad ACPI enumerator fallback */
    if (scan_enumerator_for_xhci(L"ACPI", port_idx, out_inst, out_id, out_cap,
                                 &has_phantom, &phantom_inst, phantom_id,
                                 sizeof(phantom_id) / sizeof(phantom_id[0]))) {
        return 1;
    }

    /* Phantom fallback: direct ACPI\PNP0D10\<port_idx> or saved enumerator match */
    if (g_cm.LocateDevNodeW(&inst, direct_id, CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS) {
        *out_inst = inst;
        if (out_id && out_cap > 0u) {
            wcsncpy(out_id, direct_id, out_cap - 1u);
            out_id[out_cap - 1u] = L'\0';
        }
        return 1;
    }
    if (has_phantom) {
        *out_inst = phantom_inst;
        if (out_id && out_cap > 0u) {
            wcsncpy(out_id, phantom_id, out_cap - 1u);
            out_id[out_cap - 1u] = L'\0';
        }
        return 1;
    }

    return 0;
}

static int usb_query_hotplug_state(HANDLE hLink, ASIWIN_USB_HOTPLUG_INFO *out_info, DWORD *out_err)
{
    DWORD bytes_ret = 0;

    if (out_err) {
        *out_err = ERROR_SUCCESS;
    }
    if (hLink == INVALID_HANDLE_VALUE || out_info == NULL) {
        if (out_err) {
            *out_err = ERROR_INVALID_PARAMETER;
        }
        return 0;
    }

    memset(out_info, 0, sizeof(*out_info));
    if (!DeviceIoControl(
            hLink,
            IOCTL_ASIWIN_USB_HOTPLUG_STATE,
            NULL,
            0,
            out_info,
            (DWORD)sizeof(*out_info),
            &bytes_ret,
            NULL)) {
        if (out_err) {
            *out_err = GetLastError();
        }
        return 0;
    }

    if (bytes_ret < (DWORD)sizeof(*out_info) ||
        out_info->version != 1u ||
        out_info->port_count == 0u ||
        out_info->port_count > ASIWIN_USB_MAX_PORTS) {
        if (out_err) {
            *out_err = ERROR_INVALID_DATA;
        }
        return 0;
    }
    return 1;
}

static int usb_ioctl_recycle(
    HANDLE hLink,
    uint32_t port_idx,
    uint32_t flags,
    ASIWIN_USB_RECYCLE_RESP *out_resp,
    DWORD *out_err)
{
    ASIWIN_USB_RECYCLE_REQ req;
    ASIWIN_USB_RECYCLE_RESP resp;
    DWORD bytes_ret = 0;

    if (out_err) {
        *out_err = ERROR_SUCCESS;
    }
    if (out_resp) {
        memset(out_resp, 0, sizeof(*out_resp));
    }
    if (hLink == INVALID_HANDLE_VALUE) {
        if (out_err) {
            *out_err = ERROR_INVALID_HANDLE;
        }
        return 0;
    }

    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.port_idx = port_idx;
    req.flags = flags;

    if (!DeviceIoControl(
            hLink,
            IOCTL_ASIWIN_USB_RECYCLE,
            &req,
            (DWORD)sizeof(req),
            &resp,
            (DWORD)sizeof(resp),
            &bytes_ret,
            NULL)) {
        if (out_err) {
            *out_err = GetLastError();
        }
        return 0;
    }

    if (out_resp) {
        *out_resp = resp;
    }
    if (bytes_ret < (DWORD)sizeof(resp)) {
        if (out_err) {
            *out_err = ERROR_INVALID_DATA;
        }
        return 0;
    }
    return 1;
}

static int recycle_usb_port(HANDLE hLink, uint32_t port_idx)
{
    ASIWIN_USB_HOTPLUG_INFO info;
    ASIWIN_USB_RECYCLE_RESP resp;
    DWORD err = ERROR_SUCCESS;
    uint64_t el2_st;
    uint64_t last_poll_st = 0;
    DEVINST dev_inst = 0;
    DEVINST parent_inst = 0;
    wchar_t dev_id[256];
    char dev_id_a[256];
    ULONG dn_status = 0;
    ULONG dn_problem = 0;
    PNP_VETO_TYPE veto_type = 0;
    CONFIGRET cr_qrem = CR_SUCCESS;
    CONFIGRET cr_setup = CR_NO_SUCH_DEVNODE;
    CONFIGRET cr_st = CR_NO_SUCH_DEVNODE;
    CONFIGRET cr_enable = CR_NO_SUCH_DEVNODE;
    CONFIGRET cr_reenum = CR_NO_SUCH_DEVNODE;
    int stop_used_disable = 0;
    int ioctl_ok = 0;
    int halted = 0;
    int restart_ok = 0;
    int step;

    memset(&resp, 0, sizeof(resp));
    dev_id[0] = L'\0';
    dev_id_a[0] = '\0';

    if (port_idx >= ASIWIN_USB_MAX_PORTS) {
        agent_log("USB recycle rejected: invalid port_idx=%u", (unsigned)port_idx);
        return 0;
    }

    /* Pre-flight safety check: NEVER stop any DevNode if EL2 says SKIPPED or unsupported */
    if (!usb_query_hotplug_state(hLink, &info, &err)) {
        agent_log("USB port %u recycle aborted: IOCTL_ASIWIN_USB_HOTPLUG_STATE failed (err=%lu)",
                  (unsigned)port_idx, (unsigned long)err);
        return 0;
    }
    if (port_idx >= info.port_count) {
        agent_log("USB port %u recycle aborted: port_idx >= port_count (%u)",
                  (unsigned)port_idx, (unsigned)info.port_count);
        return 0;
    }

    el2_st = info.ports[port_idx].el2_status;
    if (el2_st == ~0ULL) {
        agent_log("USB port %u recycle aborted: EL2 status unsupported (~0ULL)",
                  (unsigned)port_idx);
        return 0;
    }
    if ((el2_st & ASIWIN_EL2_USB_SKIPPED) != 0ULL) {
        agent_log("USB port %u recycle aborted: EL2 marked port SKIPPED (tethered debug; el2_status=0x%llx)",
                  (unsigned)port_idx, (unsigned long long)el2_st);
        return 0;
    }
    if ((el2_st & ASIWIN_EL2_USB_HANDED_OFF) == 0ULL) {
        agent_log("USB port %u recycle aborted: port not HANDED_OFF (el2_status=0x%llx)",
                  (unsigned)port_idx, (unsigned long long)el2_st);
        return 0;
    }

    if (!cfgmgr32_ensure_loaded()) {
        agent_log("USB port %u recycle aborted: cfgmgr32.dll could not be loaded", (unsigned)port_idx);
        return 0;
    }

    if (!find_xhci_devnode(port_idx, &dev_inst, dev_id, sizeof(dev_id) / sizeof(dev_id[0]))) {
        agent_log("USB port %u recycle aborted: xHCI DevNode (ACPI\\PNP0D10\\%u) not found",
                  (unsigned)port_idx, (unsigned)port_idx);
        return 0;
    }
    wide_to_ascii_copy(dev_id, dev_id_a, sizeof(dev_id_a));

    /* Best-effort parent lookup for fallback synchronous re-enumeration */
    if (g_cm.GetParent != NULL) {
        if (g_cm.GetParent(&parent_inst, dev_inst, 0) != CR_SUCCESS) {
            parent_inst = 0;
        }
    }

    if (g_cm.GetDevNodeStatus(&dn_status, &dn_problem, dev_inst, 0) == CR_SUCCESS) {
        agent_log("USB port %u recycle begin: devnode=%s parent=0x%lx status=0x%08lx problem=%lu el2_status=0x%llx",
                  (unsigned)port_idx, dev_id_a, (unsigned long)parent_inst, (unsigned long)dn_status,
                  (unsigned long)dn_problem, (unsigned long long)el2_st);
    } else {
        agent_log("USB port %u recycle begin: devnode=%s parent=0x%lx el2_status=0x%llx",
                  (unsigned)port_idx, dev_id_a, (unsigned long)parent_inst, (unsigned long long)el2_st);
    }

    /* Step 1: Quiesce USBXHCI.SYS cleanly BEFORE EL2 resets DWC3.
     * On Apple Silicon M2 ACPI\PNP0D10\1 has DN_DISABLEABLE=0, so CM_Disable_DevNode
     * returns CR_NOT_DISABLEABLE (0x28). Live M2 silicon verification proved
     * CM_Query_And_Remove_SubTreeW(CM_REMOVE_NO_RESTART) cleanly halts USBXHCI.SYS. */
    last_poll_st = el2_st;
    veto_type = 0;
    cr_qrem = g_cm.QueryAndRemoveSubTreeW(
        dev_inst,
        &veto_type,
        NULL,
        0,
        CM_REMOVE_NO_RESTART
    );
    if (cr_qrem == CR_SUCCESS) {
        stop_used_disable = 0;
        agent_log("USB port %u: CM_Query_And_Remove_SubTreeW(%s, NO_RESTART) OK (veto=%lu); waiting up to 3000 ms for xHCI halt...",
                  (unsigned)port_idx, dev_id_a, (unsigned long)veto_type);
    } else if (cr_qrem == CR_REMOVE_VETOED) {
        agent_log("USB port %u: CM_Query_And_Remove_SubTreeW(%s) vetoed (cr=0x%lx, veto=%lu); aborting EL2 recycle (avoiding bugcheck 0x144)",
                  (unsigned)port_idx, dev_id_a, (unsigned long)cr_qrem, (unsigned long)veto_type);
        goto restart;
    } else {
        CONFIGRET cr_disable = CR_NO_SUCH_DEVNODE;
        agent_log("USB port %u: CM_Query_And_Remove_SubTreeW(%s) failed (cr=0x%lx, veto=%lu); trying CM_Disable_DevNode fallback",
                  (unsigned)port_idx, dev_id_a, (unsigned long)cr_qrem, (unsigned long)veto_type);
        if (g_cm.DisableDevNode != NULL) {
            cr_disable = g_cm.DisableDevNode(dev_inst, CM_DISABLE_UI_NOT_OK);
        }
        if (cr_disable == CR_SUCCESS) {
            stop_used_disable = 1;
            agent_log("USB port %u: CM_Disable_DevNode(%s) fallback OK; waiting up to 3000 ms for xHCI halt...",
                      (unsigned)port_idx, dev_id_a);
        } else {
            agent_log("USB port %u: CM_Disable_DevNode(%s) fallback failed (cr=0x%lx); aborting EL2 recycle (avoiding bugcheck 0x144)",
                      (unsigned)port_idx, dev_id_a, (unsigned long)cr_disable);
            goto restart;
        }
    }

    for (step = 0; step <= 60; step++) {
        ASIWIN_USB_HOTPLUG_INFO poll_info;
        if (usb_query_hotplug_state(hLink, &poll_info, NULL) &&
            port_idx < poll_info.port_count) {
            uint64_t cur_st = poll_info.ports[port_idx].el2_status;
            last_poll_st = cur_st;
            if (cur_st != ~0ULL &&
                (((cur_st & ASIWIN_EL2_USB_HALTED) != 0ULL) ||
                 ((cur_st & ASIWIN_EL2_USB_RUNNING) == 0ULL))) {
                halted = 1;
                agent_log("USB port %u: xHCI halted after %d ms (el2_status=0x%llx)",
                          (unsigned)port_idx, step * 50, (unsigned long long)cur_st);
                break;
            }
        }
        if (step < 60) {
            Sleep(50);
        }
    }
    if (!halted) {
        agent_log("USB port %u: xHCI still RUNNING after 3000 ms (el2_status=0x%llx); aborting EL2 recycle (avoiding bugcheck 0x144)",
                  (unsigned)port_idx, (unsigned long long)last_poll_st);
        goto restart;
    }

    /* Step 2: EL2 USB2PHY power-cycle + DWC3 reset (flags bit 0 = force_halt_xhci) */
    err = ERROR_SUCCESS;
    ioctl_ok = usb_ioctl_recycle(
        hLink,
        port_idx,
        ASIWIN_USB_RECYCLE_FLAG_FORCE_HALT,
        &resp,
        &err
    );
    if (ioctl_ok) {
        agent_log("USB port %u: IOCTL_ASIWIN_USB_RECYCLE returned hvc_rc=0x%llx el2_after=0x%llx ok_count=%u",
                  (unsigned)port_idx,
                  (unsigned long long)resp.hvc_rc,
                  (unsigned long long)resp.el2_status_after,
                  (unsigned)resp.recycle_ok_count);
    } else {
        agent_log("USB port %u: IOCTL_ASIWIN_USB_RECYCLE failed (err=%lu)",
                  (unsigned)port_idx, (unsigned long)err);
    }

restart:
    /* Step 3: ALWAYS restart USBXHCI.SYS so XHC0/XHC1 is NEVER left stopped or disabled */
    if (stop_used_disable && g_cm.EnableDevNode != NULL) {
        cr_enable = g_cm.EnableDevNode(dev_inst, 0);
        if (cr_enable != CR_SUCCESS) {
            agent_log("USB port %u: CM_Enable_DevNode(%s) returned cr=0x%lx; retrying after 150 ms...",
                      (unsigned)port_idx, dev_id_a, (unsigned long)cr_enable);
            Sleep(150);
            cr_enable = g_cm.EnableDevNode(dev_inst, 0);
        }
        agent_log("USB port %u: CM_Enable_DevNode(%s) returned cr=0x%lx",
                  (unsigned)port_idx, dev_id_a, (unsigned long)cr_enable);
    }

    cr_setup = g_cm.SetupDevNode(dev_inst, CM_SETUP_DEVNODE_READY);
    dn_status = 0;
    dn_problem = 0;
    cr_st = g_cm.GetDevNodeStatus(&dn_status, &dn_problem, dev_inst, 0);
    restart_ok = (cr_setup == CR_SUCCESS && cr_st == CR_SUCCESS && dn_problem == 0u);

    if (!restart_ok) {
        agent_log("USB port %u: CM_Setup_DevNode(%s, READY) returned cr=0x%lx (status_cr=0x%lx status=0x%08lx problem=%lu); retrying after 150 ms...",
                  (unsigned)port_idx, dev_id_a, (unsigned long)cr_setup,
                  (unsigned long)cr_st, (unsigned long)dn_status, (unsigned long)dn_problem);
        Sleep(150);
        cr_setup = g_cm.SetupDevNode(dev_inst, CM_SETUP_DEVNODE_READY);
        dn_status = 0;
        dn_problem = 0;
        cr_st = g_cm.GetDevNodeStatus(&dn_status, &dn_problem, dev_inst, 0);
        restart_ok = (cr_setup == CR_SUCCESS && cr_st == CR_SUCCESS && dn_problem == 0u);
    }

    if (restart_ok) {
        agent_log("USB port %u: CM_Setup_DevNode(%s, READY) OK (status=0x%08lx problem=%lu)",
                  (unsigned)port_idx, dev_id_a, (unsigned long)dn_status, (unsigned long)dn_problem);
    } else {
        agent_log("USB port %u: CM_Setup_DevNode(%s, READY) still unhealthy after retry (cr=0x%lx status_cr=0x%lx problem=%lu); trying Enable + parent Reenumerate fallback",
                  (unsigned)port_idx, dev_id_a, (unsigned long)cr_setup,
                  (unsigned long)cr_st, (unsigned long)dn_problem);
        if (g_cm.EnableDevNode != NULL) {
            cr_enable = g_cm.EnableDevNode(dev_inst, 0);
            agent_log("USB port %u: fallback CM_Enable_DevNode(%s) returned cr=0x%lx",
                      (unsigned)port_idx, dev_id_a, (unsigned long)cr_enable);
        }
        if (parent_inst != 0 && g_cm.ReenumerateDevNode != NULL) {
            cr_reenum = g_cm.ReenumerateDevNode(parent_inst, CM_REENUMERATE_SYNCHRONOUS);
            agent_log("USB port %u: fallback CM_Reenumerate_DevNode(parent=0x%lx, SYNCHRONOUS) returned cr=0x%lx",
                      (unsigned)port_idx, (unsigned long)parent_inst, (unsigned long)cr_reenum);
        }
    }

    /* Re-locate DevNode and log final status & problem */
    {
        DEVINST final_inst = dev_inst;
        wchar_t final_id[256];
        char final_id_a[256];

        final_id[0] = L'\0';
        if (find_xhci_devnode(port_idx, &final_inst, final_id, sizeof(final_id) / sizeof(final_id[0]))) {
            wide_to_ascii_copy(final_id, final_id_a, sizeof(final_id_a));
        } else {
            final_inst = dev_inst;
            memcpy(final_id_a, dev_id_a, sizeof(final_id_a));
        }

        dn_status = 0;
        dn_problem = 0;
        cr_st = g_cm.GetDevNodeStatus(&dn_status, &dn_problem, final_inst, 0);
        if (cr_st == CR_SUCCESS) {
            agent_log("USB port %u recycle end: devnode=%s status=0x%08lx problem=%lu",
                      (unsigned)port_idx, final_id_a, (unsigned long)dn_status, (unsigned long)dn_problem);
        } else {
            agent_log("USB port %u recycle end: devnode=%s CM_Get_DevNode_Status failed (cr=0x%lx)",
                      (unsigned)port_idx, final_id_a, (unsigned long)cr_st);
        }

        if (restart_ok) {
            if (cr_st != CR_SUCCESS || dn_problem != 0u) {
                restart_ok = 0;
            }
        } else if ((cr_enable == CR_SUCCESS || cr_reenum == CR_SUCCESS) &&
                   cr_st == CR_SUCCESS && dn_problem == 0u) {
            restart_ok = 1;
        }
    }

    return (ioctl_ok && resp.hvc_rc == 0ULL && restart_ok) ? 1 : 0;
}

static DWORD WINAPI UsbHotplugMonitorThread(LPVOID param)
{
    HANDLE hLink = INVALID_HANDLE_VALUE;
    uint32_t last_handled_gen[ASIWIN_USB_MAX_PORTS];
    int has_handled_gen[ASIWIN_USB_MAX_PORTS];
    int warned_unsupported = 0;
    int opened_once = 0;

    (void)param;
    memset(last_handled_gen, 0, sizeof(last_handled_gen));
    memset(has_handled_gen, 0, sizeof(has_handled_gen));

    agent_log("USB hot-plug monitor thread started (independent of VLink).");

    while (!vlink_is_stopping()) {
        ASIWIN_USB_HOTPLUG_INFO info;
        DWORD err = ERROR_SUCCESS;
        uint32_t p;

        if (hLink == INVALID_HANDLE_VALUE) {
            hLink = open_asiwin_link();
            if (hLink == INVALID_HANDLE_VALUE) {
                if (g_stop_event && WaitForSingleObject(g_stop_event, 2000) == WAIT_OBJECT_0) {
                    break;
                }
                if (!g_stop_event) {
                    Sleep(2000);
                }
                continue;
            }
            agent_log("USB hot-plug monitor %s device successfully.",
                      opened_once ? "re-opened" : "opened");
            opened_once = 1;
            warned_unsupported = 0;
        }

        if (!usb_query_hotplug_state(hLink, &info, &err)) {
            if (err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED) {
                if (!warned_unsupported) {
                    agent_log("USB hot-plug IOCTL 0x883 not supported by current driver (err=%lu); waiting.",
                              (unsigned long)err);
                    warned_unsupported = 1;
                }
                if (g_stop_event && WaitForSingleObject(g_stop_event, 2000) == WAIT_OBJECT_0) {
                    break;
                }
                if (!g_stop_event) {
                    Sleep(2000);
                }
                continue;
            }

            agent_log("USB hot-plug state query failed (err=%lu); reopening device in 2 s.",
                      (unsigned long)err);
            CloseHandle(hLink);
            hLink = INVALID_HANDLE_VALUE;
            if (g_stop_event && WaitForSingleObject(g_stop_event, 2000) == WAIT_OBJECT_0) {
                break;
            }
            if (!g_stop_event) {
                Sleep(2000);
            }
            continue;
        }

        warned_unsupported = 0;

        for (p = 0; p < info.port_count && p < ASIWIN_USB_MAX_PORTS; p++) {
            const ASIWIN_USB_PORT_STATE *ps = &info.ports[p];
            uint64_t el2_st = ps->el2_status;

            if (ps->recycle_pending == 0u) {
                continue;
            }
            if (has_handled_gen[p] && ps->connect_gen == last_handled_gen[p]) {
                continue;
            }
            if (el2_st == ~0ULL ||
                (el2_st & ASIWIN_EL2_USB_HANDED_OFF) == 0ULL ||
                (el2_st & ASIWIN_EL2_USB_SKIPPED) != 0ULL) {
                continue;
            }

            agent_log("USB port %u hot-plug detected: recycle_pending=1 connect_gen=%u plug=%u el2_status=0x%llx",
                      (unsigned)p,
                      (unsigned)ps->connect_gen,
                      (unsigned)ps->plug_present,
                      (unsigned long long)el2_st);

            has_handled_gen[p] = 1;
            last_handled_gen[p] = ps->connect_gen;
            (void)recycle_usb_port(hLink, p);
        }

        if (g_stop_event) {
            if (WaitForSingleObject(g_stop_event, 250) == WAIT_OBJECT_0) {
                break;
            }
        } else {
            Sleep(250);
        }
    }

    if (hLink != INVALID_HANDLE_VALUE) {
        CloseHandle(hLink);
    }
    agent_log("USB hot-plug monitor thread stopped.");
    return 0;
}

static HANDLE start_usb_hotplug_monitor(void)
{
    HANDLE hThread = CreateThread(NULL, 0, UsbHotplugMonitorThread, NULL, 0, NULL);
    if (!hThread) {
        agent_log("WARNING: CreateThread(UsbHotplugMonitorThread) failed (err=%lu)",
                  (unsigned long)GetLastError());
    }
    return hThread;
}

static void stop_usb_hotplug_monitor(HANDLE hThread)
{
    if (!hThread) {
        return;
    }
    if (WaitForSingleObject(hThread, 5000) == WAIT_TIMEOUT) {
        agent_log("WARNING: UsbHotplugMonitorThread did not exit within 5000 ms.");
    }
    CloseHandle(hThread);
}

static void format_fourcc(uint32_t fourcc, char out[5])
{
    int i;
    for (i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)((fourcc >> (i * 8)) & 0xFFu);
        out[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : '.';
    }
    out[4] = '\0';
}

static void append_flag_token(char *out, size_t cap, size_t *pos, const char *tok)
{
    int n;
    if (!out || !pos || *pos + 1u >= cap) {
        return;
    }
    n = _snprintf(out + *pos, cap - *pos - 1u, "%s%s", (*pos > 0u) ? "|" : "", tok);
    if (n > 0) {
        *pos += (size_t)n;
        if (*pos >= cap - 1u) {
            *pos = cap - 1u;
        }
    }
    out[*pos] = '\0';
}

static void format_el2_usb_status(uint64_t el2_st, char *out, size_t cap)
{
    size_t pos = 0;
    if (!out || cap == 0u) {
        return;
    }
    if (el2_st == ~0ULL) {
        _snprintf(out, cap - 1u, "UNSUPPORTED (~0ULL)");
        out[cap - 1u] = '\0';
        return;
    }
    out[0] = '\0';
    if (el2_st & ASIWIN_EL2_USB_HANDED_OFF) {
        append_flag_token(out, cap, &pos, "HANDED_OFF");
    }
    if (el2_st & ASIWIN_EL2_USB_SKIPPED) {
        append_flag_token(out, cap, &pos, "SKIPPED");
    }
    if (el2_st & ASIWIN_EL2_USB_HALTED) {
        append_flag_token(out, cap, &pos, "HALTED");
    }
    if (el2_st & ASIWIN_EL2_USB_RUNNING) {
        append_flag_token(out, cap, &pos, "RUNNING");
    }
    if (el2_st & ASIWIN_EL2_USB_STANDALONE) {
        append_flag_token(out, cap, &pos, "STANDALONE");
    }
    if (pos == 0u) {
        _snprintf(out, cap - 1u, "NONE");
        out[cap - 1u] = '\0';
    }
}

static void print_usb_hotplug_info(const ASIWIN_USB_HOTPLUG_INFO *info)
{
    uint32_t p;

    printf("AsiWinAgent %s - USB-C Hot-Plug Status (version=%u, port_count=%u, poll_count=%u)\n",
           ASIWIN_AGENT_VERSION,
           (unsigned)info->version,
           (unsigned)info->port_count,
           (unsigned)info->poll_count);

    for (p = 0; p < info->port_count && p < ASIWIN_USB_MAX_PORTS; p++) {
        const ASIWIN_USB_PORT_STATE *ps = &info->ports[p];
        char fourcc[5];
        char el2_desc[128];
        DEVINST dev_inst = 0;
        wchar_t dev_id[256];
        char dev_id_a[256];

        format_fourcc(ps->mode_fourcc, fourcc);
        format_el2_usb_status(ps->el2_status, el2_desc, sizeof(el2_desc));

        printf("Port %u (XHC%u):\n", (unsigned)ps->port_idx, (unsigned)ps->port_idx);
        printf("  CD3217 I2C     : addr=0x%02X live=%u errors=%u mode=\"%s\" (0x%08X)\n",
               (unsigned)ps->i2c_addr,
               (unsigned)ps->i2c_live,
               (unsigned)ps->i2c_error_count,
               fourcc,
               (unsigned)ps->mode_fourcc);
        printf("  Plug / Roles   : present=%u flipped=%u power=%s data=%s\n",
               (unsigned)ps->plug_present,
               (unsigned)ps->orientation_flipped,
               ps->port_role_src ? "SRC" : "SNK",
               ps->data_role_dfp ? "DFP" : "UFP");
        printf("  Raw Registers  : status=0x%08X data_status=0x%08X\n",
               (unsigned)ps->status_raw,
               (unsigned)ps->data_status_raw);
        printf("  Hot-Plug State : connect_gen=%u disconnects=%u recycle_ok=%u recycle_pending=%u last_change_ms=%llu\n",
               (unsigned)ps->connect_gen,
               (unsigned)ps->disconnect_count,
               (unsigned)ps->recycle_ok_count,
               (unsigned)ps->recycle_pending,
               (unsigned long long)ps->last_change_tick_ms);
        printf("  EL2 Status     : 0x%016llX [%s]\n",
               (unsigned long long)ps->el2_status,
               el2_desc);

        if (find_xhci_devnode(p, &dev_inst, dev_id, sizeof(dev_id) / sizeof(dev_id[0]))) {
            ULONG dn_status = 0;
            ULONG dn_problem = 0;
            wide_to_ascii_copy(dev_id, dev_id_a, sizeof(dev_id_a));
            if (g_cm.GetDevNodeStatus(&dn_status, &dn_problem, dev_inst, 0) == CR_SUCCESS) {
                printf("  xHCI DevNode   : %s (status=0x%08lX problem=%lu)\n",
                       dev_id_a, (unsigned long)dn_status, (unsigned long)dn_problem);
            } else {
                printf("  xHCI DevNode   : %s\n", dev_id_a);
            }
        } else {
            printf("  xHCI DevNode   : <not found>\n");
        }
    }
}

static int run_usb_status_cli(void)
{
    HANDLE hLink;
    ASIWIN_USB_HOTPLUG_INFO info;
    DWORD err = ERROR_SUCCESS;

    hLink = open_asiwin_link();
    if (hLink == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[AsiWinAgent] Failed to open %ls (err=%lu) - ensure ApplePower.sys is running and run elevated.\n",
                g_device_path, (unsigned long)GetLastError());
        return 1;
    }

    if (!usb_query_hotplug_state(hLink, &info, &err)) {
        fprintf(stderr, "[AsiWinAgent] IOCTL_ASIWIN_USB_HOTPLUG_STATE failed (err=%lu).\n",
                (unsigned long)err);
        CloseHandle(hLink);
        return 1;
    }

    print_usb_hotplug_info(&info);
    CloseHandle(hLink);
    return 0;
}

static int run_recycle_usb_cli(uint32_t port_idx)
{
    HANDLE hLink;
    ASIWIN_USB_HOTPLUG_INFO post_info;
    int ok;

    g_running_console = 1;
    if (port_idx >= ASIWIN_USB_MAX_PORTS) {
        fprintf(stderr, "[AsiWinAgent] Invalid USB port index %u (expected 0 or 1).\n",
                (unsigned)port_idx);
        return 1;
    }

    hLink = open_asiwin_link();
    if (hLink == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[AsiWinAgent] Failed to open %ls (err=%lu) - ensure ApplePower.sys is running and run elevated.\n",
                g_device_path, (unsigned long)GetLastError());
        return 1;
    }

    ok = recycle_usb_port(hLink, port_idx);
    if (usb_query_hotplug_state(hLink, &post_info, NULL) && port_idx < post_info.port_count) {
        char el2_desc[128];
        const ASIWIN_USB_PORT_STATE *ps = &post_info.ports[port_idx];
        format_el2_usb_status(ps->el2_status, el2_desc, sizeof(el2_desc));
        printf("[AsiWinAgent] Port %u post-recycle: ok=%d recycle_ok=%u pending=%u el2=0x%016llX [%s]\n",
               (unsigned)port_idx,
               ok,
               (unsigned)ps->recycle_ok_count,
               (unsigned)ps->recycle_pending,
               (unsigned long long)ps->el2_status,
               el2_desc);
    } else {
        printf("[AsiWinAgent] Port %u recycle %s.\n",
               (unsigned)port_idx,
               ok ? "SUCCEEDED" : "FAILED");
    }

    CloseHandle(hLink);
    return ok ? 0 : 1;
}

/* ============================================================================
 * Service Installation & SafeBoot Registration
 * ============================================================================ */

static int write_safeboot_key(const wchar_t *subkey)
{
    HKEY hkey = NULL;
    LONG rc = RegCreateKeyExW(
        HKEY_LOCAL_MACHINE,
        subkey,
        0,
        NULL,
        REG_OPTION_NON_VOLATILE,
        KEY_WRITE,
        NULL,
        &hkey,
        NULL
    );
    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "[AsiWinAgent] RegCreateKeyExW failed (rc=%ld)\n", (long)rc);
        return 0;
    }
    {
        const wchar_t *val = L"Service";
        rc = RegSetValueExW(
            hkey,
            NULL,
            0,
            REG_SZ,
            (const BYTE *)val,
            (DWORD)((wcslen(val) + 1u) * sizeof(wchar_t))
        );
    }
    RegCloseKey(hkey);
    return rc == ERROR_SUCCESS;
}

static int install_service(int auto_start_now)
{
    wchar_t exe_path[MAX_PATH];
    wchar_t cmd_line[MAX_PATH + 32];
    SC_HANDLE scm = NULL;
    SC_HANDLE svc = NULL;
    SERVICE_DESCRIPTIONW desc;
    SC_ACTION actions[3];
    SERVICE_FAILURE_ACTIONSW fa;

    if (!GetModuleFileNameW(NULL, exe_path, MAX_PATH)) {
        fprintf(stderr, "[AsiWinAgent] GetModuleFileNameW failed (err=%lu)\n", (unsigned long)GetLastError());
        return 1;
    }
    _snwprintf(cmd_line, (sizeof(cmd_line) / sizeof(cmd_line[0])) - 1, L"\"%s\" --service", exe_path);
    cmd_line[(sizeof(cmd_line) / sizeof(cmd_line[0])) - 1] = L'\0';

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
    if (!scm) {
        fprintf(stderr, "[AsiWinAgent] OpenSCManagerW failed (err=%lu) - run elevated!\n", (unsigned long)GetLastError());
        return 1;
    }

    svc = CreateServiceW(
        scm,
        ASIWIN_AGENT_SERVICE_NAME,
        ASIWIN_AGENT_DISPLAY_NAME,
        SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START,
        SERVICE_ERROR_NORMAL,
        cmd_line,
        NULL,
        NULL,
        NULL,
        L"LocalSystem",
        NULL
    );
    if (!svc) {
        if (GetLastError() == ERROR_SERVICE_EXISTS) {
            svc = OpenServiceW(scm, ASIWIN_AGENT_SERVICE_NAME, SERVICE_ALL_ACCESS);
            if (svc) {
                ChangeServiceConfigW(
                    svc,
                    SERVICE_WIN32_OWN_PROCESS,
                    SERVICE_AUTO_START,
                    SERVICE_ERROR_NORMAL,
                    cmd_line,
                    NULL,
                    NULL,
                    NULL,
                    L"LocalSystem",
                    NULL,
                    ASIWIN_AGENT_DISPLAY_NAME
                );
            }
        }
    }
    if (!svc) {
        fprintf(stderr, "[AsiWinAgent] CreateServiceW/OpenServiceW failed (err=%lu)\n", (unsigned long)GetLastError());
        CloseServiceHandle(scm);
        return 1;
    }

    desc.lpDescription = (LPWSTR)ASIWIN_AGENT_DESCRIPTION;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    actions[0].Type = SC_ACTION_RESTART;
    actions[0].Delay = 2000;
    actions[1].Type = SC_ACTION_RESTART;
    actions[1].Delay = 5000;
    actions[2].Type = SC_ACTION_RESTART;
    actions[2].Delay = 10000;
    memset(&fa, 0, sizeof(fa));
    fa.dwResetPeriod = 60;
    fa.cActions = 3;
    fa.lpsaActions = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    /* Allow service to auto-start in Safe Mode (Minimal + Network) for brick-proof recovery */
    if (!write_safeboot_key(L"SYSTEM\\CurrentControlSet\\Control\\SafeBoot\\Minimal\\AsiWinAgent") ||
        !write_safeboot_key(L"SYSTEM\\CurrentControlSet\\Control\\SafeBoot\\Network\\AsiWinAgent")) {
        fprintf(stderr, "[AsiWinAgent] WARNING: Failed writing one or more SafeBoot registry keys.\n");
    } else {
        printf("[AsiWinAgent] Registered SafeBoot\\Minimal\\AsiWinAgent and SafeBoot\\Network\\AsiWinAgent.\n");
    }

    if (auto_start_now) {
        if (StartServiceW(svc, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
            printf("[AsiWinAgent] Service installed and running (LocalSystem, Auto-start).\n");
        } else {
            printf("[AsiWinAgent] Service installed (start deferred, err=%lu).\n", (unsigned long)GetLastError());
        }
    } else {
        printf("[AsiWinAgent] Service installed (LocalSystem, Auto-start, --no-start).\n");
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

static int uninstall_service(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc = NULL;
    SERVICE_STATUS st;

    if (scm) {
        svc = OpenServiceW(scm, ASIWIN_AGENT_SERVICE_NAME, SERVICE_STOP | DELETE);
        if (svc) {
            ControlService(svc, SERVICE_CONTROL_STOP, &st);
            Sleep(300);
            DeleteService(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }

    RegDeleteKeyW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\SafeBoot\\Minimal\\AsiWinAgent");
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\SafeBoot\\Network\\AsiWinAgent");
    printf("[AsiWinAgent] Service and SafeBoot keys removed.\n");
    return 0;
}

/* ============================================================================
 * Win32 Service Entrypoints & Console Handler
 * ============================================================================ */

static void report_svc_status(DWORD current_state, DWORD win32_exit, DWORD wait_hint)
{
    static DWORD checkpoint = 1;
    g_svc_status.dwCurrentState = current_state;
    g_svc_status.dwWin32ExitCode = win32_exit;
    g_svc_status.dwWaitHint = wait_hint;
    g_svc_status.dwControlsAccepted = (current_state == SERVICE_RUNNING)
        ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN)
        : 0;
    g_svc_status.dwCheckPoint = (current_state == SERVICE_RUNNING || current_state == SERVICE_STOPPED)
        ? 0
        : checkpoint++;
    if (g_svc_status_handle) {
        SetServiceStatus(g_svc_status_handle, &g_svc_status);
    }
}

static DWORD WINAPI svc_ctrl_handler(DWORD ctrl, DWORD event_type, LPVOID event_data, LPVOID ctx)
{
    (void)event_type;
    (void)event_data;
    (void)ctx;
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report_svc_status(SERVICE_STOP_PENDING, NO_ERROR, 5000);
            if (g_stop_event) {
                SetEvent(g_stop_event);
            }
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI svc_main(DWORD argc, LPWSTR *argv)
{
    HANDLE h_usb_thread = NULL;
    (void)argc;
    (void)argv;
    g_svc_status_handle = RegisterServiceCtrlHandlerExW(ASIWIN_AGENT_SERVICE_NAME, svc_ctrl_handler, NULL);
    if (!g_svc_status_handle) {
        return;
    }
    memset(&g_svc_status, 0, sizeof(g_svc_status));
    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    report_svc_status(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stop_event) {
        report_svc_status(SERVICE_STOPPED, GetLastError(), 0);
        return;
    }

    report_svc_status(SERVICE_RUNNING, NO_ERROR, 0);
    h_usb_thread = start_usb_hotplug_monitor();
    run_vlink_loop();
    stop_usb_hotplug_monitor(h_usb_thread);

    CloseHandle(g_stop_event);
    g_stop_event = NULL;
    report_svc_status(SERVICE_STOPPED, NO_ERROR, 0);
}

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type)
{
    (void)ctrl_type;
    if (g_stop_event) {
        SetEvent(g_stop_event);
    }
    return TRUE;
}

static int run_console_mode(void)
{
    HANDLE h_usb_thread = NULL;
    g_running_console = 1;
    g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stop_event) {
        return 1;
    }
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    agent_log("Running in console mode (version %s). Press Ctrl+C to exit.", ASIWIN_AGENT_VERSION);
    h_usb_thread = start_usb_hotplug_monitor();
    run_vlink_loop();
    stop_usb_hotplug_monitor(h_usb_thread);
    CloseHandle(g_stop_event);
    g_stop_event = NULL;
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    int i;
    int mode_console = 0;
    int mode_service = 0;
    int mode_install = 0;
    int mode_uninstall = 0;
    int mode_usb_status = 0;
    int mode_recycle_usb = 0;
    uint32_t recycle_port_idx = 0;
    int no_start = 0;

    for (i = 1; i < argc; i++) {
        if (_wcsicmp(argv[i], L"--install-service") == 0) {
            mode_install = 1;
        } else if (_wcsicmp(argv[i], L"--uninstall-service") == 0) {
            mode_uninstall = 1;
        } else if (_wcsicmp(argv[i], L"--no-start") == 0) {
            no_start = 1;
        } else if (_wcsicmp(argv[i], L"--console") == 0) {
            mode_console = 1;
        } else if (_wcsicmp(argv[i], L"--service") == 0) {
            mode_service = 1;
        } else if (_wcsicmp(argv[i], L"--usb-status") == 0) {
            mode_usb_status = 1;
        } else if (_wcsicmp(argv[i], L"--recycle-usb") == 0) {
            wchar_t *endp = NULL;
            unsigned long v;
            if ((i + 1) >= argc) {
                fprintf(stderr, "[AsiWinAgent] --recycle-usb requires a port index (0 or 1).\n");
                return 1;
            }
            i++;
            if (argv[i][0] == L'\0' || argv[i][0] == L'-') {
                fprintf(stderr, "[AsiWinAgent] Invalid --recycle-usb port index '%ls' (expected 0 or 1).\n", argv[i]);
                return 1;
            }
            v = wcstoul(argv[i], &endp, 10);
            if (endp == argv[i] || *endp != L'\0' || v >= ASIWIN_USB_MAX_PORTS) {
                fprintf(stderr, "[AsiWinAgent] Invalid --recycle-usb port index '%ls' (expected 0 or 1).\n", argv[i]);
                return 1;
            }
            mode_recycle_usb = 1;
            recycle_port_idx = (uint32_t)v;
        } else if (_wcsicmp(argv[i], L"--device") == 0 && (i + 1) < argc) {
            wcsncpy(g_device_path, argv[++i], (sizeof(g_device_path) / sizeof(g_device_path[0])) - 1);
            g_device_path[(sizeof(g_device_path) / sizeof(g_device_path[0])) - 1] = L'\0';
        } else if (_wcsicmp(argv[i], L"--help") == 0 || _wcsicmp(argv[i], L"-h") == 0) {
            printf("AsiWinAgent %s (Host <-> Windows EL2 VLink & USB-C Hot-Plug Agent)\n"
                   "Usage:\n"
                   "  AsiWinAgent.exe --install-service [--no-start]\n"
                   "  AsiWinAgent.exe --uninstall-service\n"
                   "  AsiWinAgent.exe --console [--device \\\\.\\AsiWinLink]\n"
                   "  AsiWinAgent.exe --service\n"
                   "  AsiWinAgent.exe --usb-status [--device \\\\.\\AsiWinLink]\n"
                   "  AsiWinAgent.exe --recycle-usb <0|1> [--device \\\\.\\AsiWinLink]\n",
                   ASIWIN_AGENT_VERSION);
            return 0;
        }
    }

    if (mode_install) {
        return install_service(!no_start);
    }
    if (mode_uninstall) {
        return uninstall_service();
    }
    if (mode_usb_status) {
        return run_usb_status_cli();
    }
    if (mode_recycle_usb) {
        return run_recycle_usb_cli(recycle_port_idx);
    }
    if (mode_console) {
        return run_console_mode();
    }

    {
        SERVICE_TABLE_ENTRYW table[] = {
            { (LPWSTR)ASIWIN_AGENT_SERVICE_NAME, svc_main },
            { NULL, NULL }
        };
        if (!StartServiceCtrlDispatcherW(table)) {
            if (!mode_service && GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                return run_console_mode();
            }
            return 1;
        }
    }
    return 0;
}

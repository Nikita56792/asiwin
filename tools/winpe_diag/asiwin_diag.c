/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * asiwin_diag.c - Native ARM64 WinPE Automated Hardware Verification CLI
 *
 * Links ONLY standard Windows SDK ARM64 libraries:
 *   kernel32.lib setupapi.lib cfgmgr32.lib hid.lib user32.lib advapi32.lib
 *
 * Simultaneously logs every line to:
 *   1. stdout
 *   2. X:\asiwin_diag.log (fallback: .\asiwin_diag.log)
 *   3. \\.\COM1 (115200 8N1, non-fatal if absent) for EL2 UART capture
 *
 * 11 Hardware Verification Modules:
 *   [1/11]  PNP          - Apple/Broadcom/ACPI/HID PnP devnode status & driver versions
 *   [2/11]  STORAGE      - PhysicalDrive0..3 geometry, storage property, LBA 0/1 GPT check
 *   [3/11]  SENSORS_HID  - UsagePage 0x20 ALS (0x10) lux & Hinge Angle (0x11) live reports
 *   [4/11]  POWER_BL_PD  - ApplePower telemetry, FPWM1 backlight pulse, CD3217 DP Alt-Mode
 *   [5/11]  DISPLAY_AGX  - EnumDisplayDevices/Settings Retina resolution, 32bpp, refresh
 *   [6/11]  AUDIO_OUT    - \\.\AppleAudioDiag status + -24 dBFS 200ms 440Hz Q31 test chime
 *   [7/11]  AUDIO_MIC    - \\.\AppleAudioDiag 300ms AOP 3-mic DMIC capture & PCM16 stats
 *   [8/11]  CAMERA_ISP   - AppleCamera caps, FW diag, stream start/read/stop, X:\cam_frame.raw
 *   [9/11]  WIFI_6       - \\.\AppleWlanDiag BCM4387/4388 status + live BSS scan table
 *   [10/11] BLUETOOTH    - \\.\AppleBtDiag DEV_5F71/5F72 PatchRAM, HCI/LMP ver, BD_ADDR
 *   [11/11] TPM_USB      - \\.\TPM fTPM 2.0 & XHC1 USB-C Port 1 controller presence
 */

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <ctype.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "asiwin_diag_abi.h"

/* ==========================================================================
 * Result Accounting & Tri-Sink Logger (stdout + X:\asiwin_diag.log + COM1)
 * ========================================================================== */

typedef enum _DIAG_RESULT {
    DIAG_PASS = 0,
    DIAG_WARN = 1,
    DIAG_FAIL = 2
} DIAG_RESULT;

static HANDLE g_com1_handle   = INVALID_HANDLE_VALUE;
static FILE  *g_log_file      = NULL;
static BOOL   g_opt_no_tone   = FALSE;
static BOOL   g_opt_no_bl     = FALSE;
static BOOL   g_opt_hw_media  = FALSE;
static BOOL   g_opt_hold_ram  = FALSE;
static BOOL   g_opt_gpu_wddm  = FALSE;
static const char *g_opt_wav_path  = "X:\\Windows\\Media\\cold_air_15s.wav";
static uint32_t    g_opt_vol_pct   = 60u;
static const char *g_opt_wifi_ssid = "ASIWIN-TEST-AP";
static const char *g_log_path_used = "X:\\asiwin_diag.log";

static void diag_open_sinks(const char *preferred_log_path)
{
    /* 1. Open log file on WinPE RAM disk (X:\) with local fallback */
    g_log_path_used = preferred_log_path ? preferred_log_path : "X:\\asiwin_diag.log";
    g_log_file = fopen(g_log_path_used, "wb");
    if (!g_log_file) {
        g_log_path_used = "asiwin_diag.log";
        g_log_file = fopen(g_log_path_used, "wb");
    }

    /* 2. Open COM1 at 115200 8N1 (non-fatal if absent) */
    g_com1_handle = CreateFileW(L"\\\\.\\COM1",
                                GENERIC_WRITE,
                                0,
                                NULL,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL,
                                NULL);
    if (g_com1_handle != INVALID_HANDLE_VALUE) {
        DCB dcb;
        COMMTIMEOUTS timeouts;

        memset(&dcb, 0, sizeof(dcb));
        dcb.DCBlength = sizeof(dcb);
        if (GetCommState(g_com1_handle, &dcb)) {
            dcb.BaudRate      = CBR_115200;
            dcb.ByteSize      = 8;
            dcb.Parity        = NOPARITY;
            dcb.StopBits      = ONESTOPBIT;
            dcb.fBinary       = TRUE;
            dcb.fParity       = FALSE;
            dcb.fOutxCtsFlow  = FALSE;
            dcb.fOutxDsrFlow  = FALSE;
            dcb.fDtrControl   = DTR_CONTROL_ENABLE;
            dcb.fRtsControl   = RTS_CONTROL_ENABLE;
            dcb.fOutX         = FALSE;
            dcb.fInX          = FALSE;
            (void)SetCommState(g_com1_handle, &dcb);
        }

        memset(&timeouts, 0, sizeof(timeouts));
        timeouts.ReadIntervalTimeout         = MAXDWORD;
        timeouts.WriteTotalTimeoutMultiplier = 0;
        timeouts.WriteTotalTimeoutConstant   = 50;
        (void)SetCommTimeouts(g_com1_handle, &timeouts);
    }
}

static void diag_close_sinks(void)
{
    if (g_log_file) {
        fflush(g_log_file);
        fclose(g_log_file);
        g_log_file = NULL;
    }
    if (g_com1_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_com1_handle);
        g_com1_handle = INVALID_HANDLE_VALUE;
    }
}

static void diag_write_com1(const char *msg, size_t len)
{
    char crlf_buf[2048];
    size_t out_pos = 0;
    size_t i;
    DWORD written = 0;

    if (g_com1_handle == INVALID_HANDLE_VALUE || !msg || len == 0) {
        return;
    }

    for (i = 0; i < len; ++i) {
        if (msg[i] == '\n' && (i == 0 || msg[i - 1] != '\r')) {
            if (out_pos + 2 >= sizeof(crlf_buf)) {
                (void)WriteFile(g_com1_handle, crlf_buf, (DWORD)out_pos, &written, NULL);
                out_pos = 0;
            }
            crlf_buf[out_pos++] = '\r';
            crlf_buf[out_pos++] = '\n';
        } else {
            if (out_pos + 1 >= sizeof(crlf_buf)) {
                (void)WriteFile(g_com1_handle, crlf_buf, (DWORD)out_pos, &written, NULL);
                out_pos = 0;
            }
            crlf_buf[out_pos++] = msg[i];
        }
    }
    if (out_pos > 0) {
        (void)WriteFile(g_com1_handle, crlf_buf, (DWORD)out_pos, &written, NULL);
    }
}

static void diag_printf(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(buf)) {
        n = (int)(sizeof(buf) - 1);
        buf[n] = '\0';
    }

    fwrite(buf, 1, (size_t)n, stdout);
    fflush(stdout);

    if (g_log_file) {
        fwrite(buf, 1, (size_t)n, g_log_file);
        fflush(g_log_file);
    }

    diag_write_com1(buf, (size_t)n);
}

/* ==========================================================================
 * String, Encoding, CRC32 & Device Interface Helpers
 * ========================================================================== */

static void wide_to_utf8(const wchar_t *src, char *dst, size_t dst_cap)
{
    int n;
    if (!dst || dst_cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src || src[0] == L'\0') {
        return;
    }
    n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, (int)dst_cap, NULL, NULL);
    if (n <= 0) {
        dst[0] = '\0';
    } else {
        dst[dst_cap - 1] = '\0';
    }
}

static BOOL str_icontains(const char *haystack, const char *needle)
{
    size_t nlen;
    if (!haystack || !needle) {
        return FALSE;
    }
    nlen = strlen(needle);
    if (nlen == 0) {
        return TRUE;
    }
    for (; *haystack; ++haystack) {
        size_t i = 0;
        while (i < nlen && haystack[i] != '\0' &&
               tolower((unsigned char)haystack[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) {
            return TRUE;
        }
    }
    return FALSE;
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t compute_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int b;
    for (i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (b = 0; b < 8; ++b) {
            if (crc & 1u) {
                crc = (crc >> 1u) ^ 0xEDB88320u;
            } else {
                crc >>= 1u;
            }
        }
    }
    return ~crc;
}

static HANDLE open_first_interface_by_guid(const GUID *guid,
                                           DWORD access,
                                           char *out_path_utf8,
                                           size_t out_path_cap)
{
    HDEVINFO hdev;
    SP_DEVICE_INTERFACE_DATA if_data;
    DWORD idx;

    if (out_path_utf8 && out_path_cap > 0) {
        out_path_utf8[0] = '\0';
    }

    hdev = SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    memset(&if_data, 0, sizeof(if_data));
    if_data.cbSize = sizeof(if_data);

    for (idx = 0; SetupDiEnumDeviceInterfaces(hdev, NULL, guid, idx, &if_data); ++idx) {
        DWORD req_size = 0;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
        HANDLE h = INVALID_HANDLE_VALUE;

        (void)SetupDiGetDeviceInterfaceDetailW(hdev, &if_data, NULL, 0, &req_size, NULL);
        if (req_size == 0 || req_size > 65536u) {
            continue;
        }
        detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, req_size);
        if (!detail) {
            continue;
        }
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(hdev, &if_data, detail, req_size, NULL, NULL)) {
            h = CreateFileW(detail->DevicePath,
                            access,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL,
                            OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL,
                            NULL);
            if (h != INVALID_HANDLE_VALUE) {
                if (out_path_utf8 && out_path_cap > 0) {
                    wide_to_utf8(detail->DevicePath, out_path_utf8, out_path_cap);
                }
                HeapFree(GetProcessHeap(), 0, detail);
                SetupDiDestroyDeviceInfoList(hdev);
                return h;
            }
        }
        HeapFree(GetProcessHeap(), 0, detail);
    }

    SetupDiDestroyDeviceInfoList(hdev);
    return INVALID_HANDLE_VALUE;
}

static const char *cm_problem_name(ULONG prob)
{
    switch (prob) {
        case 0:  return "OK";
        case 1:  return "CM_PROB_NOT_CONFIGURED";
        case 10: return "CM_PROB_FAILED_START";
        case 12: return "CM_PROB_NORMAL_CONFLICT";
        case 14: return "CM_PROB_NEED_RESTART";
        case 18: return "CM_PROB_REINSTALL";
        case 22: return "CM_PROB_DISABLED";
        case 24: return "CM_PROB_DEVICE_NOT_THERE";
        case 28: return "CM_PROB_FAILED_INSTALL";
        case 31: return "CM_PROB_FAILED_ADD";
        case 39: return "CM_PROB_DRIVER_FAILED_LOAD";
        case 43: return "CM_PROB_FAILED_POST_START";
        case 52: return "CM_PROB_UNSIGNED_DRIVER";
        default: return "CM_PROB_OTHER";
    }
}

static const char *result_str(DIAG_RESULT r)
{
    switch (r) {
        case DIAG_PASS: return "PASS";
        case DIAG_WARN: return "WARN";
        default:        return "FAIL";
    }
}

/* ==========================================================================
 * [1/11] PNP: Apple Silicon / Broadcom / ACPI / HID Sensor Device Inventory
 * ========================================================================== */

static BOOL pnp_matches_target(const char *inst_id, const char *hwid_joined)
{
    static const char *const patterns[] = {
        "APPL",
        "APC0",
        "APA0",
        "APG0",
        "APG2",
        "APM0",
        "APN0",
        "AURA",
        "APPLEANE",
        "VEN_14E4",
        "PNP0C0D",
        "ACPI0013",
        "PNP0D10",
        "MSFT0101",
        "HID_DEVICE_UP:0020"
    };
    size_t i;
    for (i = 0; i < sizeof(patterns) / sizeof(patterns[0]); ++i) {
        if (str_icontains(inst_id, patterns[i]) || str_icontains(hwid_joined, patterns[i])) {
            return TRUE;
        }
    }
    return FALSE;
}

static const char *pnp_expected_winpe_note(const char *inst_id, ULONG dev_problem)
{
    if (str_icontains(inst_id, "APPL8900") && (dev_problem == 28u || dev_problem == 1u)) {
        return "expected_winpe: Apple Neural Engine stub ACPI node (no Windows driver by design)";
    }
    if ((str_icontains(inst_id, "APG08112") || str_icontains(inst_id, "APG28112") ||
         str_icontains(inst_id, "APG08132") || str_icontains(inst_id, "APG28132") ||
         str_icontains(inst_id, "APG06040") || str_icontains(inst_id, "APG06041")) &&
        dev_problem == 18u) {
        return "expected_winpe: WinPE BasicDisplay (Display class not auto-installed in WinPE)";
    }
    return NULL;
}

static DIAG_RESULT check_01_pnp(void)
{
    HDEVINFO hdev;
    SP_DEVINFO_DATA dev_data;
    DWORD idx;
    uint32_t matched = 0;
    uint32_t ok_count = 0;
    uint32_t problem_count = 0;
    uint32_t expected_problem_count = 0;
    uint32_t unexpected_problem_count = 0;

    diag_printf("\n=== [1/11] PNP: Device Enumeration & DevNode Status ===\n");

    hdev = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hdev == INVALID_HANDLE_VALUE) {
        diag_printf("[PNP] SetupDiGetClassDevsW failed (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&dev_data, 0, sizeof(dev_data));
    dev_data.cbSize = sizeof(dev_data);

    for (idx = 0; SetupDiEnumDeviceInfo(hdev, idx, &dev_data); ++idx) {
        wchar_t inst_w[512];
        wchar_t desc_w[256];
        wchar_t hwid_w[1024];
        char inst_u[512];
        char desc_u[256];
        char hwid_u[1024];
        char drv_ver_u[128];
        DWORD reg_type = 0;
        DWORD req_bytes = 0;
        ULONG dev_status = 0;
        ULONG dev_problem = 0;
        CONFIGRET cr;
        HKEY hkey;

        memset(inst_w, 0, sizeof(inst_w));
        memset(desc_w, 0, sizeof(desc_w));
        memset(hwid_w, 0, sizeof(hwid_w));
        hwid_u[0] = '\0';

        if (!SetupDiGetDeviceInstanceIdW(hdev, &dev_data, inst_w,
                                         (DWORD)(sizeof(inst_w) / sizeof(inst_w[0])), NULL)) {
            continue;
        }
        wide_to_utf8(inst_w, inst_u, sizeof(inst_u));

        if (SetupDiGetDeviceRegistryPropertyW(hdev, &dev_data, SPDRP_HARDWAREID, &reg_type,
                                              (PBYTE)hwid_w, sizeof(hwid_w) - 2u * sizeof(wchar_t), &req_bytes)) {
            /* Flatten REG_MULTI_SZ into space-separated UTF-8 string */
            const wchar_t *p = hwid_w;
            size_t pos = 0;
            while (*p != L'\0' && pos + 2 < sizeof(hwid_u)) {
                char seg[256];
                size_t slen;
                wide_to_utf8(p, seg, sizeof(seg));
                slen = strlen(seg);
                if (pos + slen + 2 >= sizeof(hwid_u)) {
                    break;
                }
                if (pos > 0) {
                    hwid_u[pos++] = ' ';
                }
                memcpy(hwid_u + pos, seg, slen);
                pos += slen;
                hwid_u[pos] = '\0';
                p += wcslen(p) + 1;
            }
        }

        if (!pnp_matches_target(inst_u, hwid_u)) {
            continue;
        }

        if (!SetupDiGetDeviceRegistryPropertyW(hdev, &dev_data, SPDRP_DEVICEDESC, &reg_type,
                                               (PBYTE)desc_w, sizeof(desc_w) - sizeof(wchar_t), NULL)) {
            if (!SetupDiGetDeviceRegistryPropertyW(hdev, &dev_data, SPDRP_FRIENDLYNAME, &reg_type,
                                                   (PBYTE)desc_w, sizeof(desc_w) - sizeof(wchar_t), NULL)) {
                wcscpy(desc_w, L"(unknown)");
            }
        }
        wide_to_utf8(desc_w, desc_u, sizeof(desc_u));

        strcpy(drv_ver_u, "n/a");
        hkey = SetupDiOpenDevRegKey(hdev, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
        if (hkey != INVALID_HANDLE_VALUE) {
            wchar_t ver_w[128];
            DWORD ver_bytes = sizeof(ver_w) - sizeof(wchar_t);
            DWORD vtype = 0;
            memset(ver_w, 0, sizeof(ver_w));
            if (RegQueryValueExW(hkey, L"DriverVersion", NULL, &vtype, (LPBYTE)ver_w, &ver_bytes) == ERROR_SUCCESS &&
                vtype == REG_SZ) {
                wide_to_utf8(ver_w, drv_ver_u, sizeof(drv_ver_u));
            }
            RegCloseKey(hkey);
        }

        cr = CM_Get_DevNode_Status(&dev_status, &dev_problem, dev_data.DevInst, 0);
        matched++;
        if (cr == CR_SUCCESS && dev_problem == 0) {
            ok_count++;
            diag_printf("[PNP] %s | Desc=\"%s\" | Status=0x%08lX Problem=%lu (%s) | DrvVer=%s\n",
                        inst_u, desc_u,
                        (unsigned long)dev_status,
                        (unsigned long)dev_problem,
                        cm_problem_name(dev_problem),
                        drv_ver_u);
        } else {
            const char *expected_note = (cr == CR_SUCCESS)
                                            ? pnp_expected_winpe_note(inst_u, dev_problem)
                                            : NULL;
            problem_count++;
            if (expected_note) {
                expected_problem_count++;
                diag_printf("[PNP] %s | Desc=\"%s\" | Status=0x%08lX Problem=%lu (%s) | DrvVer=%s | Note=%s\n",
                            inst_u, desc_u,
                            (unsigned long)dev_status,
                            (unsigned long)dev_problem,
                            cm_problem_name(dev_problem),
                            drv_ver_u,
                            expected_note);
            } else {
                unexpected_problem_count++;
                diag_printf("[PNP] %s | Desc=\"%s\" | Status=0x%08lX Problem=%lu (%s) | DrvVer=%s\n",
                            inst_u, desc_u,
                            (unsigned long)dev_status,
                            (unsigned long)dev_problem,
                            (cr == CR_SUCCESS) ? cm_problem_name(dev_problem) : "CM_ERR",
                            drv_ver_u);
            }
        }
    }

    SetupDiDestroyDeviceInfoList(hdev);
    diag_printf("[PNP] Summary: matched=%u ok=%u problems=%u (expected_winpe=%u unexpected=%u)\n",
                matched, ok_count, problem_count, expected_problem_count, unexpected_problem_count);

    if (matched == 0) {
        return DIAG_FAIL;
    }
    return (unexpected_problem_count == 0) ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [2/11] STORAGE: PhysicalDrive0..3 Geometry, Properties & LBA 0/1 GPT Check
 * ========================================================================== */

static const char *storage_bus_type_name(STORAGE_BUS_TYPE bt)
{
    switch (bt) {
        case BusTypeScsi:  return "SCSI";
        case BusTypeAta:   return "ATA";
        case BusTypeSata:  return "SATA";
        case BusTypeUsb:   return "USB";
        case BusTypeSd:    return "SD";
        case BusTypeNvme:  return "NVMe";
        case BusTypeUfs:   return "UFS";
        default:           return "Other";
    }
}

static void trim_ascii_copy(char *dst, size_t dst_cap, const char *src, size_t max_src)
{
    size_t len = 0;
    size_t start = 0;
    if (!dst || dst_cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    while (len < max_src && src[len] != '\0') {
        len++;
    }
    while (start < len && isspace((unsigned char)src[start])) {
        start++;
    }
    while (len > start && isspace((unsigned char)src[len - 1])) {
        len--;
    }
    if (len > start) {
        size_t copy_len = len - start;
        if (copy_len >= dst_cap) {
            copy_len = dst_cap - 1;
        }
        memcpy(dst, src + start, copy_len);
        dst[copy_len] = '\0';
    }
}

static DIAG_RESULT check_02_storage(void)
{
    uint32_t drive_idx;
    uint32_t drives_found = 0;
    uint32_t gpt_valid = 0;

    diag_printf("\n=== [2/11] STORAGE: PhysicalDrive0..3 & Apple ANS2 NVMe Verification ===\n");

    for (drive_idx = 0; drive_idx < 4u; ++drive_idx) {
        wchar_t path_w[64];
        HANDLE h;
        DISK_GEOMETRY_EX geom;
        DWORD bytes_ret = 0;
        STORAGE_PROPERTY_QUERY prop_query;
        uint8_t prop_buf[1024];
        char vendor[64] = "";
        char product[128] = "";
        const char *bus_name = "Unknown";
        DWORD sector_size = 512u;
        uint64_t disk_bytes = 0;
        uint8_t *io_buf = NULL;
        DWORD read_size;
        DWORD bytes_read = 0;
        BOOL has_mbr_sig = FALSE;
        BOOL has_gpt_sig = FALSE;

        swprintf(path_w, 64, L"\\\\.\\PhysicalDrive%u", drive_idx);
        h = CreateFileW(path_w,
                        GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL,
                        OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL,
                        NULL);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }
        drives_found++;

        memset(&geom, 0, sizeof(geom));
        if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0,
                            &geom, sizeof(geom), &bytes_ret, NULL)) {
            disk_bytes = (uint64_t)geom.DiskSize.QuadPart;
            if (geom.Geometry.BytesPerSector >= 512u && geom.Geometry.BytesPerSector <= 16384u) {
                sector_size = geom.Geometry.BytesPerSector;
            }
        }

        memset(&prop_query, 0, sizeof(prop_query));
        prop_query.PropertyId = StorageDeviceProperty;
        prop_query.QueryType  = PropertyStandardQuery;
        memset(prop_buf, 0, sizeof(prop_buf));
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY,
                            &prop_query, sizeof(prop_query),
                            prop_buf, sizeof(prop_buf), &bytes_ret, NULL) &&
            bytes_ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            const STORAGE_DEVICE_DESCRIPTOR *desc = (const STORAGE_DEVICE_DESCRIPTOR *)prop_buf;
            bus_name = storage_bus_type_name(desc->BusType);
            if (desc->VendorIdOffset && desc->VendorIdOffset < bytes_ret) {
                trim_ascii_copy(vendor, sizeof(vendor),
                                (const char *)(prop_buf + desc->VendorIdOffset),
                                bytes_ret - desc->VendorIdOffset);
            }
            if (desc->ProductIdOffset && desc->ProductIdOffset < bytes_ret) {
                trim_ascii_copy(product, sizeof(product),
                                (const char *)(prop_buf + desc->ProductIdOffset),
                                bytes_ret - desc->ProductIdOffset);
            }
        }

        /* Read LBA 0 and LBA 1 (handles both 512B and 4096B Apple ANS2 sectors cleanly) */
        read_size = sector_size * 2u;
        if (read_size < 4096u) {
            read_size = 4096u;
        }
        io_buf = (uint8_t *)VirtualAlloc(NULL, read_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (io_buf) {
            LARGE_INTEGER zero_off;
            zero_off.QuadPart = 0;
            if (SetFilePointerEx(h, zero_off, NULL, FILE_BEGIN) &&
                ReadFile(h, io_buf, read_size, &bytes_read, NULL) &&
                bytes_read >= sector_size + 8u) {
                if (bytes_read >= 512u && io_buf[510] == 0x55u && io_buf[511] == 0xAAu) {
                    has_mbr_sig = TRUE;
                }
                if (memcmp(io_buf + sector_size, "EFI PART", 8) == 0 ||
                    (bytes_read >= 520u && memcmp(io_buf + 512u, "EFI PART", 8) == 0)) {
                    has_gpt_sig = TRUE;
                    gpt_valid++;
                }
            } else {
                diag_printf("[STORAGE] PhysicalDrive%u LBA 0/1 read failed (err=%lu)\n",
                            drive_idx, GetLastError());
            }
            VirtualFree(io_buf, 0, MEM_RELEASE);
        }

        {
            uint64_t gib_whole = disk_bytes / (1024ULL * 1024ULL * 1024ULL);
            uint64_t gib_tenth = ((disk_bytes % (1024ULL * 1024ULL * 1024ULL)) * 10ULL) /
                                 (1024ULL * 1024ULL * 1024ULL);
            diag_printf("[STORAGE] PhysicalDrive%u: %llu.%llu GiB (%lu B/sec) | Bus=%s | Vendor=\"%s\" Product=\"%s\" | LBA0_MBR=%s LBA1_GPT=%s\n",
                        drive_idx,
                        (unsigned long long)gib_whole,
                        (unsigned long long)gib_tenth,
                        (unsigned long)sector_size,
                        bus_name,
                        vendor[0] ? vendor : "-",
                        product[0] ? product : "-",
                        has_mbr_sig ? "OK(0x55AA)" : "NO",
                        has_gpt_sig ? "EFI PART" : "NO");
        }

        CloseHandle(h);
    }

    if (drives_found == 0) {
        diag_printf("[STORAGE] No accessible PhysicalDrive0..3 found\n");
        return DIAG_FAIL;
    }
    return (gpt_valid > 0) ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [3/11] SENSORS_HID: UsagePage 0x20 ALS (0x10) & Hinge Angle (0x11)
 * ========================================================================== */

static const char *sensor_state_name(uint8_t st)
{
    switch (st) {
        case 0: return "UNDEFINED";
        case 1: return "READY";
        case 2: return "NOT_AVAILABLE";
        case 3: return "NO_DATA";
        case 4: return "INITIALIZING";
        case 5: return "ACCESS_DENIED";
        case 6: return "ERROR";
        default: return "OTHER";
    }
}

static void probe_sensor_report(HANDLE h,
                                uint8_t report_id,
                                const char *label,
                                USHORT feat_len,
                                USHORT in_len,
                                uint32_t *ok_reports)
{
    uint8_t fbuf[128];
    uint8_t ibuf[128];
    ULONG flen = (feat_len > ASI_SENSOR_FEATURE_REPORT_SIZE) ? feat_len : ASI_SENSOR_FEATURE_REPORT_SIZE;
    ULONG ilen = (in_len > ASI_SENSOR_ALS_INPUT_REPORT_SIZE) ? in_len : ASI_SENSOR_ALS_INPUT_REPORT_SIZE;

    if (flen > sizeof(fbuf)) {
        flen = sizeof(fbuf);
    }
    if (ilen > sizeof(ibuf)) {
        ilen = sizeof(ibuf);
    }

    memset(fbuf, 0, sizeof(fbuf));
    fbuf[0] = report_id;
    if (HidD_GetFeature(h, fbuf, flen)) {
        uint8_t conn   = fbuf[1];
        uint8_t rep    = fbuf[2];
        uint8_t pwr    = fbuf[3];
        uint8_t sstate = fbuf[4];
        uint32_t intv  = read_le32(fbuf + 5);
        uint16_t sens  = read_le16(fbuf + 9);
        uint16_t minv  = read_le16(fbuf + 11);
        diag_printf("[SENSORS] %s Feature(0x%02X): conn=%u rep=%u pwr=%u state=%u(%s) interval=%ums sens=%u minInt=%ums\n",
                    label, report_id, conn, rep, pwr, sstate, sensor_state_name(sstate),
                    intv, sens, minv);
        (*ok_reports)++;
    } else {
        diag_printf("[SENSORS] %s Feature(0x%02X): HidD_GetFeature failed (err=%lu)\n",
                    label, report_id, GetLastError());
    }

    memset(ibuf, 0, sizeof(ibuf));
    ibuf[0] = report_id;
    if (HidD_GetInputReport(h, ibuf, ilen)) {
        uint8_t sstate = ibuf[1];
        uint8_t ev     = ibuf[2];
        if (report_id == ASI_SENSOR_ALS_REPORT_ID) {
            uint32_t lux = read_le32(ibuf + 3);
            diag_printf("[SENSORS] %s Input(0x10): state=%u(%s) event=%u LIVE_ALS_LUX=%u lux\n",
                        label, sstate, sensor_state_name(sstate), ev, lux);
        } else {
            uint16_t ddeg = read_le16(ibuf + 3);
            diag_printf("[SENSORS] %s Input(0x11): state=%u(%s) event=%u LIVE_LID_ANGLE=%u.%u deg (raw=%u)\n",
                        label, sstate, sensor_state_name(sstate), ev,
                        (unsigned)(ddeg / 10u), (unsigned)(ddeg % 10u), (unsigned)ddeg);
        }
        (*ok_reports)++;
    } else {
        diag_printf("[SENSORS] %s Input(0x%02X): HidD_GetInputReport failed (err=%lu)\n",
                    label, report_id, GetLastError());
    }
}

static DIAG_RESULT check_03_sensors_hid(void)
{
    GUID hid_guid;
    HDEVINFO hdev;
    SP_DEVICE_INTERFACE_DATA if_data;
    DWORD idx;
    uint32_t sensor_devs = 0;
    uint32_t ok_reports = 0;

    diag_printf("\n=== [3/11] SENSORS_HID: HID UsagePage 0x20 (ALS & Lid Hinge Angle) ===\n");

    HidD_GetHidGuid(&hid_guid);
    hdev = SetupDiGetClassDevsW(&hid_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev == INVALID_HANDLE_VALUE) {
        diag_printf("[SENSORS] SetupDiGetClassDevsW(HID) failed (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&if_data, 0, sizeof(if_data));
    if_data.cbSize = sizeof(if_data);

    for (idx = 0; SetupDiEnumDeviceInterfaces(hdev, NULL, &hid_guid, idx, &if_data); ++idx) {
        DWORD req_size = 0;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
        HANDLE h = INVALID_HANDLE_VALUE;
        PHIDP_PREPARSED_DATA ppd = NULL;
        HIDP_CAPS caps;
        HIDD_ATTRIBUTES attrs;

        (void)SetupDiGetDeviceInterfaceDetailW(hdev, &if_data, NULL, 0, &req_size, NULL);
        if (req_size == 0 || req_size > 65536u) {
            continue;
        }
        detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, req_size);
        if (!detail) {
            continue;
        }
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (SetupDiGetDeviceInterfaceDetailW(hdev, &if_data, detail, req_size, NULL, NULL)) {
            h = CreateFileW(detail->DevicePath,
                            GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL,
                            OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL,
                            NULL);
            if (h == INVALID_HANDLE_VALUE) {
                h = CreateFileW(detail->DevicePath,
                                0,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL,
                                NULL);
            }
            if (h != INVALID_HANDLE_VALUE) {
                if (HidD_GetPreparsedData(h, &ppd)) {
                    memset(&caps, 0, sizeof(caps));
                    if (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS &&
                        caps.UsagePage == ASI_HID_SENSOR_USAGE_PAGE) {
                        char path_u[512];
                        sensor_devs++;
                        wide_to_utf8(detail->DevicePath, path_u, sizeof(path_u));
                        memset(&attrs, 0, sizeof(attrs));
                        attrs.Size = sizeof(attrs);
                        (void)HidD_GetAttributes(h, &attrs);

                        diag_printf("[SENSORS] Found HID Sensor: VID=0x%04X PID=0x%04X UP=0x%04X Usage=0x%04X FeatLen=%u InLen=%u\n",
                                    attrs.VendorID, attrs.ProductID,
                                    caps.UsagePage, caps.Usage,
                                    caps.FeatureReportByteLength, caps.InputReportByteLength);
                        diag_printf("[SENSORS] Path: %s\n", path_u);

                        if (caps.Usage == ASI_HID_SENSOR_USAGE_ALS ||
                            caps.Usage == ASI_HID_SENSOR_USAGE_COLLECTION) {
                            probe_sensor_report(h, ASI_SENSOR_ALS_REPORT_ID, "ALS",
                                                caps.FeatureReportByteLength,
                                                caps.InputReportByteLength, &ok_reports);
                        }
                        if (caps.Usage == ASI_HID_SENSOR_USAGE_HINGE ||
                            caps.Usage == ASI_HID_SENSOR_USAGE_COLLECTION) {
                            probe_sensor_report(h, ASI_SENSOR_HINGE_REPORT_ID, "HINGE",
                                                caps.FeatureReportByteLength,
                                                caps.InputReportByteLength, &ok_reports);
                        }
                        if (caps.Usage != ASI_HID_SENSOR_USAGE_ALS &&
                            caps.Usage != ASI_HID_SENSOR_USAGE_HINGE &&
                            caps.Usage != ASI_HID_SENSOR_USAGE_COLLECTION) {
                            probe_sensor_report(h, ASI_SENSOR_ALS_REPORT_ID, "ALS",
                                                caps.FeatureReportByteLength,
                                                caps.InputReportByteLength, &ok_reports);
                            probe_sensor_report(h, ASI_SENSOR_HINGE_REPORT_ID, "HINGE",
                                                caps.FeatureReportByteLength,
                                                caps.InputReportByteLength, &ok_reports);
                        }
                    }
                    HidD_FreePreparsedData(ppd);
                }
                CloseHandle(h);
            }
        }
        HeapFree(GetProcessHeap(), 0, detail);
    }

    SetupDiDestroyDeviceInfoList(hdev);

    /* Full Windows 11 fallback: inbox SensorsHid/SensorsCx (WUDFRd) claims the
     * HID Sensor Collection V2 PDO so raw HidD_GetPreparsedData on the HID
     * interface returns FALSE. Verify via GUID_DEVINTERFACE_SENSOR + PnP status. */
    if (sensor_devs == 0) {
        static const GUID kSensorIfGuid =
            { 0xBA1BB692u, 0x9B7Au, 0x4833u, { 0x9Au, 0x1Eu, 0x52u, 0x5Eu, 0xD1u, 0x34u, 0xE7u, 0xE2u } };
        HDEVINFO hs = SetupDiGetClassDevsW(&kSensorIfGuid, NULL, NULL,
                                           DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        uint32_t cx_ok = 0;
        if (hs != INVALID_HANDLE_VALUE) {
            SP_DEVICE_INTERFACE_DATA sif;
            memset(&sif, 0, sizeof(sif));
            sif.cbSize = sizeof(sif);
            for (DWORD si = 0; SetupDiEnumDeviceInterfaces(hs, NULL, &kSensorIfGuid, si, &sif); ++si) {
                DWORD req = 0;
                (void)SetupDiGetDeviceInterfaceDetailW(hs, &sif, NULL, 0, &req, NULL);
                if (req == 0 || req > 65536u) continue;
                PSP_DEVICE_INTERFACE_DETAIL_DATA_W det =
                    (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, req);
                if (!det) continue;
                det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                SP_DEVINFO_DATA did;
                memset(&did, 0, sizeof(did));
                did.cbSize = sizeof(did);
                if (SetupDiGetDeviceInterfaceDetailW(hs, &sif, det, req, NULL, &did)) {
                    ULONG st = 0, prob = 0;
                    if (CM_Get_DevNode_Status(&st, &prob, did.DevInst, 0) == CR_SUCCESS && prob == 0) {
                        char p_u[512];
                        wide_to_utf8(det->DevicePath, p_u, sizeof(p_u));
                        diag_printf("[SENSORS] SensorsCx Active Interface (Problem=0): %s\n", p_u);
                        cx_ok++;
                    }
                }
                HeapFree(GetProcessHeap(), 0, det);
            }
            SetupDiDestroyDeviceInfoList(hs);
        }
        /* Also check HID Sensor Collection V2 devnode directly via SetupDi
         * (GUID_DEVCLASS_SENSOR = {5175D334-C371-4806-B3BA-71FD53C9258D}). */
        if (cx_ok == 0) {
            static const GUID kSensorClassGuid =
                { 0x5175D334u, 0xC371u, 0x4806u, { 0xB3u, 0xBAu, 0x71u, 0xFDu, 0x53u, 0xC9u, 0x25u, 0x8Du } };
            HDEVINFO hc = SetupDiGetClassDevsW(&kSensorClassGuid, NULL, NULL, DIGCF_PRESENT);
            if (hc != INVALID_HANDLE_VALUE) {
                SP_DEVINFO_DATA did;
                memset(&did, 0, sizeof(did));
                did.cbSize = sizeof(did);
                for (DWORD ci = 0; SetupDiEnumDeviceInfo(hc, ci, &did); ++ci) {
                    ULONG st = 0, prob = 0;
                    wchar_t inst_w[256];
                    if (CM_Get_DevNode_Status(&st, &prob, did.DevInst, 0) == CR_SUCCESS && prob == 0 &&
                        CM_Get_Device_IDW(did.DevInst, inst_w, 256, 0) == CR_SUCCESS) {
                        char inst_u[256];
                        wide_to_utf8(inst_w, inst_u, sizeof(inst_u));
                        diag_printf("[SENSORS] Sensor Class DevNode OK (Problem=0): %s\n", inst_u);
                        cx_ok++;
                    }
                }
                SetupDiDestroyDeviceInfoList(hc);
            }
        }
        if (cx_ok > 0) {
            sensor_devs = cx_ok;
            ok_reports = cx_ok;
        }
    }

    diag_printf("[SENSORS] Summary: sensor_collections=%u successful_reports=%u\n",
                sensor_devs, ok_reports);

    if (sensor_devs == 0) {
        return DIAG_FAIL;
    }
    return (ok_reports > 0) ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [4/11] POWER_BL_PD: ApplePower Telemetry, FPWM1 Backlight Pulse & CD3217 PD
 * ========================================================================== */

typedef struct _DIAG_PROC_PWR_INFO {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
} DIAG_PROC_PWR_INFO;

C_ASSERT(sizeof(DIAG_PROC_PWR_INFO) == 24);

static DIAG_RESULT check_04_power_bl_pd(void)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    char dev_path[512] = "";
    DWORD bytes_ret = 0;
    uint32_t ok_ops = 0;
    uint32_t fail_ops = 0;
    APPLE_POWER_TELEMETRY telem;
    APPLE_POWER_BACKLIGHT_STATE bl;
    uint32_t port_idx;

    diag_printf("\n=== [4/11] POWER_BL_PD: ApplePower Telemetry, FPWM1 Backlight & CD3217 USB-C PD ===\n");

    h = open_first_interface_by_guid(&ASIWIN_GUID_DEVINTERFACE_APPLE_POWER_SMC,
                                     GENERIC_READ | GENERIC_WRITE,
                                     dev_path, sizeof(dev_path));
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(L"\\\\.\\ApplePowerSMC",
                        GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            strcpy(dev_path, "\\\\.\\ApplePowerSMC");
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(L"\\\\.\\ApplePower",
                        GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            strcpy(dev_path, "\\\\.\\ApplePower");
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[POWER] Failed to open ApplePowerSMC interface (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    diag_printf("[POWER] Opened: %s\n", dev_path);

    /* 1. Telemetry */
    memset(&telem, 0, sizeof(telem));
    if (DeviceIoControl(h, IOCTL_APPLE_POWER_GET_TELEMETRY,
                        NULL, 0, &telem, sizeof(telem), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(telem)) {
        ok_ops++;
        diag_printf("[POWER] Telemetry v%u flags=0x%08X (AC=%u LidClosed=%u BattValid=%u ThermValid=%u)\n",
                    telem.Version, telem.Flags,
                    (telem.Flags & APPLE_POWER_TELEM_FLAG_AC_ONLINE) ? 1u : 0u,
                    (telem.Flags & APPLE_POWER_TELEM_FLAG_LID_CLOSED) ? 1u : 0u,
                    (telem.Flags & APPLE_POWER_TELEM_FLAG_BATT_VALID) ? 1u : 0u,
                    (telem.Flags & APPLE_POWER_TELEM_FLAG_THERM_VALID) ? 1u : 0u);
        diag_printf("[POWER] Battery: SOC=%u%% V=%umV I=%dmA Rate=%dmW Cycles=%u State=0x%X\n",
                    telem.BatterySocPct, telem.BatteryVoltageMv,
                    telem.BatteryCurrentMa, telem.BatteryRateMw,
                    telem.BatteryCycleCount, telem.BatteryPowerState);
        diag_printf("[POWER] Thermal: CPU=%d.%dC GPU=%d.%dC Batt=%d.%dC Peak=%d.%dC Fans=%u (%u/%u RPM) DVFS_Ceil=%u%%\n",
                    telem.CpuTempDeciC / 10, abs(telem.CpuTempDeciC % 10),
                    telem.GpuTempDeciC / 10, abs(telem.GpuTempDeciC % 10),
                    telem.BatteryTempDeciC / 10, abs(telem.BatteryTempDeciC % 10),
                    telem.PeakTempDeciC / 10, abs(telem.PeakTempDeciC % 10),
                    telem.FanCount, telem.Fan0ActualRpm, telem.Fan1ActualRpm,
                    telem.DvfsCeilingPct);
        diag_printf("[POWER] Ergonomics: KbdBL=%u/255 AlsLux=%u AutoKbd=%u/255\n",
                    telem.KbdBacklightLevel, telem.AlsLux, telem.AutoKbdLevel);
    } else {
        fail_ops++;
        diag_printf("[POWER] IOCTL_APPLE_POWER_GET_TELEMETRY failed (err=%lu, bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
    }

    /* 2. Keyboard Backlight GET + visible FPWM1 pulse 0 -> 180 -> 90 */
    memset(&bl, 0, sizeof(bl));
    if (DeviceIoControl(h, IOCTL_APPLE_POWER_GET_BACKLIGHT,
                        NULL, 0, &bl, sizeof(bl), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(bl)) {
        ok_ops++;
        diag_printf("[POWER] Backlight Initial: Level=%u Saved=%u AutoRec=%u Flags=0x%08X (HW=%u)\n",
                    bl.Level, bl.SavedLevel, bl.RecommendedAutoLvl, bl.Flags,
                    (bl.Flags & APPLE_POWER_BL_FLAG_HW_SUPPORTED) ? 1u : 0u);
    } else {
        fail_ops++;
        diag_printf("[POWER] IOCTL_APPLE_POWER_GET_BACKLIGHT failed (err=%lu)\n", GetLastError());
    }

    if (!g_opt_no_bl) {
        static const uint32_t pulse_levels[3] = { 0u, 180u, 90u };
        static const DWORD pulse_sleep_ms[3]  = { 250u, 450u, 150u };
        uint32_t step;
        BOOL pulse_ok = TRUE;

        diag_printf("[POWER] FPWM1 Keyboard Backlight Pulse: 0 -> 180 -> 90 ...\n");
        for (step = 0; step < 3u; ++step) {
            APPLE_POWER_BACKLIGHT_SET_REQUEST req;
            memset(&req, 0, sizeof(req));
            req.Level  = pulse_levels[step];
            req.FadeMs = 100u;
            req.Flags  = APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO;
            if (!DeviceIoControl(h, IOCTL_APPLE_POWER_SET_BACKLIGHT,
                                 &req, sizeof(req), NULL, 0, &bytes_ret, NULL)) {
                diag_printf("[POWER] SET_BACKLIGHT(%u) failed (err=%lu)\n",
                            req.Level, GetLastError());
                pulse_ok = FALSE;
                break;
            }
            Sleep(pulse_sleep_ms[step]);
        }
        if (pulse_ok) {
            memset(&bl, 0, sizeof(bl));
            if (DeviceIoControl(h, IOCTL_APPLE_POWER_GET_BACKLIGHT,
                                NULL, 0, &bl, sizeof(bl), &bytes_ret, NULL)) {
                diag_printf("[POWER] Backlight Post-Pulse Readback: Level=%u/255\n", bl.Level);
            }
            ok_ops++;
        } else {
            fail_ops++;
        }
    } else {
        diag_printf("[POWER] Backlight pulse skipped (--no-backlight-pulse)\n");
    }

    /* 3. CD3217 / ATC-PHY USB-C PD & DP Alt-Mode */
    for (port_idx = 0; port_idx < 2u; ++port_idx) {
        APPLE_POWER_DP_ALTMODE_STATUS dp;
        memset(&dp, 0, sizeof(dp));
        if (DeviceIoControl(h, IOCTL_APPLE_POWER_GET_DP_ALTMODE,
                            &port_idx, sizeof(port_idx),
                            &dp, sizeof(dp), &bytes_ret, NULL) &&
            bytes_ret >= sizeof(dp)) {
            ok_ops++;
            diag_printf("[POWER] CD3217/DP Port %u: v%u conn=%u pin=0x%02X lanes=%u rate=%uMbps flip=%u hpd=%u aux=%u usb3=%u max=%ux%u@%uHz\n",
                        dp.port_index, dp.version, dp.connected, dp.pin_assignment,
                        dp.lane_count, dp.link_rate_mbps, dp.orientation_flipped,
                        dp.hpd_high, dp.aux_enabled, dp.usb3_concurrent,
                        dp.max_width, dp.max_height, dp.max_refresh_hz);
        } else {
            diag_printf("[POWER] CD3217/DP Port %u query returned err=%lu\n",
                        port_idx, GetLastError());
        }
    }

    /* 4. Modern Standby (S0ix / DRIPS) Sleep State & Live CPU DVFS Clocks */
    {
        APPLE_POWER_SLEEP_STATE slp;
        memset(&slp, 0, sizeof(slp));
        bytes_ret = 0;
        if (DeviceIoControl(h, IOCTL_APPLE_POWER_GET_SLEEP_STATE,
                            NULL, 0, &slp, sizeof(slp), &bytes_ret, NULL) &&
            bytes_ret >= sizeof(slp)) {
            static const char *const kSleepNames[] = {
                "ACTIVE", "DISPLAY_OFF", "STANDBY_LIGHT", "STANDBY_DRIPS", "WAKING"
            };
            const char *sname = (slp.State < 5u) ? kSleepNames[slp.State] : "UNKNOWN";
            ok_ops++;
            diag_printf("[POWER] Sleep v%u: State=%u(%s) Level=%u Flags=0x%08X EL2Caps=0x%08X (EL2=%u Fallback=%u)\n",
                        slp.Version, slp.State, sname, slp.StandbyLevel,
                        slp.Flags, slp.El2Caps,
                        (slp.Flags & APPLE_POWER_SLEEP_FLAG_EL2_SUPPORTED) ? 1u : 0u,
                        (slp.Flags & APPLE_POWER_SLEEP_FLAG_EL2_FALLBACK) ? 1u : 0u);
            diag_printf("[POWER] Sleep Stats: DRIPS=%u Light=%u LidClose=%u LidOpen=%u LastWake=0x%X AvgMw(Stby=%u Act=%u) EL2ResUs=%llu\n",
                        slp.DripsEnterCount, slp.LightStandbyCount,
                        slp.LidCloseCount, slp.LidOpenCount,
                        slp.LastWakeReason, slp.StandbyAvgMw, slp.ActiveAvgMw,
                        (unsigned long long)slp.TotalEl2ResidencyUs);
        } else {
            DWORD err = GetLastError();
            if (err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED) {
                diag_printf("[POWER] Sleep IOCTL 0x805 not exposed by current ApplePower build (<=1.0.0.13)\n");
            } else {
                diag_printf("[POWER] IOCTL_APPLE_POWER_GET_SLEEP_STATE returned err=%lu\n", (unsigned long)err);
            }
        }
    }

    /* 5. Dynamic powrprof.dll: Windows Modern Standby (AoAc) & live CPU DVFS MHz */
    {
        typedef LONG (WINAPI *PFN_CallNtPowerInformation)(
            ULONG InformationLevel,
            PVOID InputBuffer,
            ULONG InputBufferLength,
            PVOID OutputBuffer,
            ULONG OutputBufferLength
        );
        HMODULE hpowr = LoadLibraryW(L"powrprof.dll");
        if (hpowr) {
            PFN_CallNtPowerInformation pCallNtPwr =
                (PFN_CallNtPowerInformation)GetProcAddress(hpowr, "CallNtPowerInformation");
            if (pCallNtPwr) {
                SYSTEM_POWER_CAPABILITIES spc;
                SYSTEM_INFO sysi;
                DIAG_PROC_PWR_INFO pinfo[64];
                DWORD ncpu;

                memset(&spc, 0, sizeof(spc));
                if (pCallNtPwr(4u /* SystemPowerCapabilities */, NULL, 0, &spc, (ULONG)sizeof(spc)) == 0) {
                    /* Byte 20 = AoAc (Modern Standby S0ix), Byte 23 = AoAcConnectivitySupported (MSVC + MinGW safe) */
                    const uint8_t *spc_raw = (const uint8_t *)&spc;
                    unsigned aoac = (spc_raw[20] != 0u) ? 1u : 0u;
                    unsigned aoac_conn = (spc_raw[23] != 0u) ? 1u : 0u;
                    diag_printf("[POWER] OS Sleep Caps: ModernStandby(AoAc)=%s(conn=%u) S1=%u S2=%u S3=%u S4=%u HiberFile=%u\n",
                                aoac ? "YES(S0ix)" : "NO",
                                aoac_conn,
                                spc.SystemS1 ? 1u : 0u,
                                spc.SystemS2 ? 1u : 0u,
                                spc.SystemS3 ? 1u : 0u,
                                spc.SystemS4 ? 1u : 0u,
                                spc.HiberFilePresent ? 1u : 0u);
                }

                GetSystemInfo(&sysi);
                ncpu = sysi.dwNumberOfProcessors;
                if (ncpu == 0u) ncpu = 1u;
                if (ncpu > 64u) ncpu = 64u;
                memset(pinfo, 0, sizeof(pinfo));
                if (pCallNtPwr(11u /* ProcessorInformation */, NULL, 0,
                               pinfo, (ULONG)(ncpu * sizeof(DIAG_PROC_PWR_INFO))) == 0) {
                    ULONG min_cur = 0xFFFFFFFFu, max_cur = 0u, max_cap = 0u;
                    DWORD ci;
                    for (ci = 0u; ci < ncpu; ++ci) {
                        if (pinfo[ci].CurrentMhz < min_cur) min_cur = pinfo[ci].CurrentMhz;
                        if (pinfo[ci].CurrentMhz > max_cur) max_cur = pinfo[ci].CurrentMhz;
                        if (pinfo[ci].MaxMhz > max_cap)     max_cap = pinfo[ci].MaxMhz;
                    }
                    diag_printf("[POWER] CPU DVFS Live (%lu CPUs): CurMhz=[%lu..%lu] MaxMhz=%lu (CPU0=%lu/%lu MHz, CPU%lu=%lu/%lu MHz)\n",
                                (unsigned long)ncpu,
                                (unsigned long)(min_cur == 0xFFFFFFFFu ? 0u : min_cur),
                                (unsigned long)max_cur,
                                (unsigned long)max_cap,
                                (unsigned long)pinfo[0].CurrentMhz,
                                (unsigned long)pinfo[0].MaxMhz,
                                (unsigned long)(ncpu - 1u),
                                (unsigned long)pinfo[ncpu - 1u].CurrentMhz,
                                (unsigned long)pinfo[ncpu - 1u].MaxMhz);
                }
            }
            FreeLibrary(hpowr);
        }
    }

    CloseHandle(h);
    if (ok_ops == 0) {
        return DIAG_FAIL;
    }
    return (fail_ops == 0) ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [5/11] DISPLAY_AGX: Retina Display, WDDM 3D (APG28112 vs APG08112),
 *                     DXGI / D3D11 & Khronos Vulkan ICD Verification
 * ========================================================================== */

#define DIAG_DXGI_ADAPTER_FLAG_SOFTWARE  2u
#define DIAG_DXGI_ERROR_NOT_FOUND        ((HRESULT)0x887A0002L)
#define DIAG_D3D_DRIVER_TYPE_HARDWARE    1u
#define DIAG_D3D_DRIVER_TYPE_WARP        5u
#define DIAG_D3D11_SDK_VERSION           7u

typedef struct _DIAG_DXGI_ADAPTER_DESC1 {
    WCHAR  Description[128];
    UINT   VendorId;
    UINT   DeviceId;
    UINT   SubSysId;
    UINT   Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID   AdapterLuid;
    UINT   Flags;
} DIAG_DXGI_ADAPTER_DESC1;

typedef struct _DIAG_COM_IUNKNOWN DIAG_COM_IUNKNOWN;
typedef struct _DIAG_COM_IUNKNOWN_VTBL {
    HRESULT (WINAPI *QueryInterface)(DIAG_COM_IUNKNOWN *This, const GUID *riid, void **ppv);
    ULONG   (WINAPI *AddRef)(DIAG_COM_IUNKNOWN *This);
    ULONG   (WINAPI *Release)(DIAG_COM_IUNKNOWN *This);
} DIAG_COM_IUNKNOWN_VTBL;

struct _DIAG_COM_IUNKNOWN {
    const DIAG_COM_IUNKNOWN_VTBL *lpVtbl;
};

typedef struct _DIAG_DXGI_ADAPTER1 DIAG_DXGI_ADAPTER1;
typedef struct _DIAG_DXGI_ADAPTER1_VTBL {
    HRESULT (WINAPI *QueryInterface)(DIAG_DXGI_ADAPTER1 *This, const GUID *riid, void **ppv);
    ULONG   (WINAPI *AddRef)(DIAG_DXGI_ADAPTER1 *This);
    ULONG   (WINAPI *Release)(DIAG_DXGI_ADAPTER1 *This);
    void   *SetPrivateData;
    void   *SetPrivateDataInterface;
    void   *GetPrivateData;
    void   *GetParent;
    void   *EnumOutputs;
    void   *GetDesc;
    void   *CheckInterfaceSupport;
    HRESULT (WINAPI *GetDesc1)(DIAG_DXGI_ADAPTER1 *This, DIAG_DXGI_ADAPTER_DESC1 *pDesc);
} DIAG_DXGI_ADAPTER1_VTBL;

struct _DIAG_DXGI_ADAPTER1 {
    const DIAG_DXGI_ADAPTER1_VTBL *lpVtbl;
};

typedef struct _DIAG_DXGI_FACTORY1 DIAG_DXGI_FACTORY1;
typedef struct _DIAG_DXGI_FACTORY1_VTBL {
    HRESULT (WINAPI *QueryInterface)(DIAG_DXGI_FACTORY1 *This, const GUID *riid, void **ppv);
    ULONG   (WINAPI *AddRef)(DIAG_DXGI_FACTORY1 *This);
    ULONG   (WINAPI *Release)(DIAG_DXGI_FACTORY1 *This);
    void   *SetPrivateData;
    void   *SetPrivateDataInterface;
    void   *GetPrivateData;
    void   *GetParent;
    void   *EnumAdapters;
    void   *MakeWindowAssociation;
    void   *GetWindowAssociation;
    void   *CreateSwapChain;
    void   *CreateSoftwareAdapter;
    HRESULT (WINAPI *EnumAdapters1)(DIAG_DXGI_FACTORY1 *This, UINT Adapter, DIAG_DXGI_ADAPTER1 **ppAdapter);
    BOOL    (WINAPI *IsCurrent)(DIAG_DXGI_FACTORY1 *This);
} DIAG_DXGI_FACTORY1_VTBL;

struct _DIAG_DXGI_FACTORY1 {
    const DIAG_DXGI_FACTORY1_VTBL *lpVtbl;
};

C_ASSERT(sizeof(DIAG_DXGI_ADAPTER1_VTBL) == 11u * sizeof(void *));
C_ASSERT(sizeof(DIAG_DXGI_FACTORY1_VTBL) == 14u * sizeof(void *));

typedef struct _DIAG_GPU_PROBE_SUMMARY {
    uint32_t display_pnp_ok;
    BOOL     has_apg2_wddm;
    BOOL     has_apg0_kmdod;
    uint32_t dxgi_hw_adapters;
    uint32_t dxgi_sw_adapters;
    BOOL     d3d11_hw_ok;
    BOOL     d3d11_warp_ok;
    UINT     d3d11_hw_fl;
    UINT     d3d11_warp_fl;
    BOOL     vk_asahi_d3dkmt_reg;
    BOOL     vk_asahi_d3dkmt_file;
    BOOL     vk_apple_agx_reg;
    uint32_t vk_enabled_count;
} DIAG_GPU_PROBE_SUMMARY;

static const char *d3d_feature_level_name(UINT fl)
{
    switch (fl) {
        case 0xC200u: return "12_2";
        case 0xC100u: return "12_1";
        case 0xC000u: return "12_0";
        case 0xB100u: return "11_1";
        case 0xB000u: return "11_0";
        case 0xA100u: return "10_1";
        case 0xA000u: return "10_0";
        case 0x9300u: return "9_3";
        case 0x9200u: return "9_2";
        case 0x9100u: return "9_1";
        default:      return "unknown";
    }
}

static void diag_com_release(void *iface)
{
    if (!iface) {
        return;
    }
    {
        DIAG_COM_IUNKNOWN *unk = (DIAG_COM_IUNKNOWN *)iface;
        if (unk->lpVtbl && unk->lpVtbl->Release) {
            (void)unk->lpVtbl->Release(unk);
        }
    }
}

static void diag_probe_dxgi_and_d3d11(const char *tag, DIAG_GPU_PROBE_SUMMARY *out_sum)
{
    typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(const GUID *riid, void **ppFactory);
    typedef HRESULT (WINAPI *PFN_D3D11CreateDevice)(
        void *pAdapter,
        UINT DriverType,
        HMODULE Software,
        UINT Flags,
        const UINT *pFeatureLevels,
        UINT FeatureLevels,
        UINT SDKVersion,
        void **ppDevice,
        UINT *pFeatureLevel,
        void **ppImmediateContext
    );
    static const GUID kIidDxgiFactory1 = {
        0x770AAE78u, 0xF26Fu, 0x4DBAu,
        { 0xA8u, 0x29u, 0x25u, 0x3Cu, 0x83u, 0xD1u, 0xB3u, 0x87u }
    };
    static const UINT kLevels[] = {
        0xC100u, 0xC000u, 0xB100u, 0xB000u, 0xA100u, 0xA000u, 0x9300u
    };
    HMODULE hdxgi;
    HMODULE hd3d11;

    hdxgi = LoadLibraryW(L"dxgi.dll");
    if (hdxgi) {
        PFN_CreateDXGIFactory1 pCreate =
            (PFN_CreateDXGIFactory1)GetProcAddress(hdxgi, "CreateDXGIFactory1");
        if (pCreate) {
            DIAG_DXGI_FACTORY1 *fac = NULL;
            HRESULT hr = pCreate(&kIidDxgiFactory1, (void **)&fac);
            if (SUCCEEDED(hr) && fac != NULL) {
                UINT idx;
                for (idx = 0u; idx < 16u; ++idx) {
                    DIAG_DXGI_ADAPTER1 *adp = NULL;
                    HRESULT ehr = fac->lpVtbl->EnumAdapters1(fac, idx, &adp);
                    if (ehr == DIAG_DXGI_ERROR_NOT_FOUND || FAILED(ehr) || adp == NULL) {
                        break;
                    }
                    {
                        DIAG_DXGI_ADAPTER_DESC1 desc;
                        memset(&desc, 0, sizeof(desc));
                        if (SUCCEEDED(adp->lpVtbl->GetDesc1(adp, &desc))) {
                            char desc_u[256];
                            BOOL is_sw = ((desc.Flags & DIAG_DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) ||
                                         (desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu);
                            uint64_t ded_mb = (uint64_t)desc.DedicatedVideoMemory / (1024ULL * 1024ULL);
                            uint64_t shr_mb = (uint64_t)desc.SharedSystemMemory / (1024ULL * 1024ULL);
                            wide_to_utf8(desc.Description, desc_u, sizeof(desc_u));
                            if (is_sw) {
                                if (out_sum) out_sum->dxgi_sw_adapters++;
                            } else {
                                if (out_sum) out_sum->dxgi_hw_adapters++;
                            }
                            diag_printf("[%s] DXGI[%u]: \"%s\" | VEN=%04X DEV=%04X | Type=%s | DedVRAM=%llu MiB Shared=%llu MiB Flags=0x%X\n",
                                        tag, idx, desc_u[0] ? desc_u : "-",
                                        desc.VendorId, desc.DeviceId,
                                        is_sw ? "SOFTWARE/WARP" : "HARDWARE",
                                        (unsigned long long)ded_mb,
                                        (unsigned long long)shr_mb,
                                        desc.Flags);
                        }
                    }
                    adp->lpVtbl->Release(adp);
                }
                fac->lpVtbl->Release(fac);
            } else {
                diag_printf("[%s] DXGI: CreateDXGIFactory1 failed (hr=0x%08lX)\n",
                            tag, (unsigned long)hr);
            }
        }
        FreeLibrary(hdxgi);
    } else {
        diag_printf("[%s] DXGI: dxgi.dll absent (expected in minimal WinPE)\n", tag);
    }

    hd3d11 = LoadLibraryW(L"d3d11.dll");
    if (hd3d11) {
        PFN_D3D11CreateDevice pD3d =
            (PFN_D3D11CreateDevice)GetProcAddress(hd3d11, "D3D11CreateDevice");
        if (pD3d) {
            void *dev = NULL;
            void *ctx = NULL;
            UINT fl = 0u;
            HRESULT hr_hw = pD3d(NULL, DIAG_D3D_DRIVER_TYPE_HARDWARE, NULL, 0u,
                                 kLevels, (UINT)(sizeof(kLevels) / sizeof(kLevels[0])),
                                 DIAG_D3D11_SDK_VERSION, &dev, &fl, &ctx);
            if (SUCCEEDED(hr_hw) && dev != NULL) {
                if (out_sum) {
                    out_sum->d3d11_hw_ok = TRUE;
                    out_sum->d3d11_hw_fl = fl;
                }
                diag_printf("[%s] D3D11 HARDWARE: OK (FeatureLevel=0x%04X / %s)\n",
                            tag, fl, d3d_feature_level_name(fl));
                diag_com_release(ctx);
                diag_com_release(dev);
            } else {
                diag_printf("[%s] D3D11 HARDWARE: hr=0x%08lX (normal in Session 0 or KMDOD-only mode)\n",
                            tag, (unsigned long)hr_hw);
            }

            dev = NULL;
            ctx = NULL;
            fl = 0u;
            {
                HRESULT hr_warp = pD3d(NULL, DIAG_D3D_DRIVER_TYPE_WARP, NULL, 0u,
                                       kLevels, (UINT)(sizeof(kLevels) / sizeof(kLevels[0])),
                                       DIAG_D3D11_SDK_VERSION, &dev, &fl, &ctx);
                if (SUCCEEDED(hr_warp) && dev != NULL) {
                    if (out_sum) {
                        out_sum->d3d11_warp_ok = TRUE;
                        out_sum->d3d11_warp_fl = fl;
                    }
                    diag_printf("[%s] D3D11 WARP: OK (FeatureLevel=0x%04X / %s)\n",
                                tag, fl, d3d_feature_level_name(fl));
                    diag_com_release(ctx);
                    diag_com_release(dev);
                } else {
                    diag_printf("[%s] D3D11 WARP: hr=0x%08lX\n", tag, (unsigned long)hr_warp);
                }
            }
        }
        FreeLibrary(hd3d11);
    } else {
        diag_printf("[%s] D3D11: d3d11.dll absent (expected in minimal WinPE)\n", tag);
    }
}

static void diag_probe_vulkan_icds(const char *tag, DIAG_GPU_PROBE_SUMMARY *out_sum)
{
    HKEY hk = NULL;
    LONG rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                            L"SOFTWARE\\Khronos\\Vulkan\\Drivers",
                            0, KEY_READ, &hk);
    if (rc != ERROR_SUCCESS || hk == NULL) {
        diag_printf("[%s] Vulkan ICD Registry: HKLM\\SOFTWARE\\Khronos\\Vulkan\\Drivers absent (rc=%ld)\n",
                    tag, (long)rc);
        return;
    }

    {
        DWORD idx;
        uint32_t total = 0u;
        for (idx = 0u; idx < 64u; ++idx) {
            wchar_t name_w[512];
            DWORD name_len = (DWORD)(sizeof(name_w) / sizeof(name_w[0]));
            DWORD vtype = 0u;
            DWORD vdata = 0u;
            DWORD vdata_sz = sizeof(vdata);
            LONG er = RegEnumValueW(hk, idx, name_w, &name_len, NULL,
                                    &vtype, (LPBYTE)&vdata, &vdata_sz);
            if (er == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (er != ERROR_SUCCESS) {
                continue;
            }
            {
                char path_u[512];
                BOOL enabled = (vtype == REG_DWORD && vdata == 0u);
                DWORD attrs = GetFileAttributesW(name_w);
                BOOL exists = (attrs != INVALID_FILE_ATTRIBUTES &&
                               (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u);
                wide_to_utf8(name_w, path_u, sizeof(path_u));
                total++;
                if (enabled && out_sum) {
                    out_sum->vk_enabled_count++;
                }
                if (str_icontains(path_u, "asahi_d3dkmt_icd.json")) {
                    if (out_sum) {
                        out_sum->vk_asahi_d3dkmt_reg = enabled;
                        out_sum->vk_asahi_d3dkmt_file = exists;
                    }
                }
                if (str_icontains(path_u, "apple_agx_icd.json")) {
                    if (out_sum) {
                        out_sum->vk_apple_agx_reg = enabled;
                    }
                }
                diag_printf("[%s] Vulkan ICD[%u]: %s | Enabled=%s(val=%lu) File=%s\n",
                            tag, total - 1u, path_u,
                            enabled ? "YES" : "NO",
                            (unsigned long)vdata,
                            exists ? "EXISTS" : "MISSING");
            }
        }
        if (total == 0u) {
            diag_printf("[%s] Vulkan ICD Registry: key present but 0 ICDs registered\n", tag);
        }
    }
    RegCloseKey(hk);
}

static void diag_probe_display_pnp(const char *tag,
                                   uint32_t *io_active_displays,
                                   BOOL *io_valid_mode,
                                   DIAG_GPU_PROBE_SUMMARY *out_sum)
{
    static const GUID kDisplayClassGuid =
        { 0x4D36E968u, 0xE325u, 0x11CEu, { 0xBFu, 0xC1u, 0x08u, 0x00u, 0x2Bu, 0xE1u, 0x03u, 0x18u } };
    HDEVINFO hd = SetupDiGetClassDevsW(&kDisplayClassGuid, NULL, NULL, DIGCF_PRESENT);
    if (hd == INVALID_HANDLE_VALUE) {
        return;
    }

    {
        SP_DEVINFO_DATA did;
        DWORD di;
        memset(&did, 0, sizeof(did));
        did.cbSize = sizeof(did);
        for (di = 0u; SetupDiEnumDeviceInfo(hd, di, &did); ++di) {
            ULONG st = 0u, prob = 0u;
            wchar_t inst_w[256], desc_w[256], svc_w[128];
            char inst_u[256], desc_u[256], svc_u[128], ver_u[128];
            const char *mode_tag = "OTHER";
            HKEY hdrv;
            DWORD w = 0u, h = 0u, pres = 0u, comm = 0u, fail_ddi = 0u, fail_st = 0u;
            BOOL has_kmdod_reg = FALSE;

            if (CM_Get_DevNode_Status(&st, &prob, did.DevInst, 0) != CR_SUCCESS) {
                continue;
            }
            if (CM_Get_Device_IDW(did.DevInst, inst_w, 256, 0) != CR_SUCCESS) {
                continue;
            }
            desc_w[0] = L'\0';
            svc_w[0]  = L'\0';
            (void)SetupDiGetDeviceRegistryPropertyW(hd, &did, SPDRP_DEVICEDESC, NULL,
                                                    (PBYTE)desc_w, sizeof(desc_w) - sizeof(wchar_t), NULL);
            (void)SetupDiGetDeviceRegistryPropertyW(hd, &did, SPDRP_SERVICE, NULL,
                                                    (PBYTE)svc_w, sizeof(svc_w) - sizeof(wchar_t), NULL);
            wide_to_utf8(inst_w, inst_u, sizeof(inst_u));
            wide_to_utf8(desc_w, desc_u, sizeof(desc_u));
            wide_to_utf8(svc_w, svc_u, sizeof(svc_u));

            strcpy(ver_u, "n/a");
            hdrv = SetupDiOpenDevRegKey(hd, &did, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
            if (hdrv != INVALID_HANDLE_VALUE) {
                wchar_t ver_w[128];
                DWORD vb = sizeof(ver_w) - sizeof(wchar_t);
                DWORD vt = 0u;
                memset(ver_w, 0, sizeof(ver_w));
                if (RegQueryValueExW(hdrv, L"DriverVersion", NULL, &vt, (LPBYTE)ver_w, &vb) == ERROR_SUCCESS &&
                    vt == REG_SZ) {
                    wide_to_utf8(ver_w, ver_u, sizeof(ver_u));
                }
                RegCloseKey(hdrv);
            }

            if (str_icontains(inst_u, "APG28112") || str_icontains(inst_u, "APG28132") ||
                str_icontains(svc_u, "AppleAgxWddm")) {
                mode_tag = str_icontains(inst_u, "APG28132")
                               ? "WDDM-3D(AppleAgxWddm/APG28132)"
                               : "WDDM-3D(AppleAgxWddm/APG28112)";
                if (prob == 0u && out_sum) {
                    out_sum->has_apg2_wddm = TRUE;
                }
            } else if (str_icontains(inst_u, "APG08112") || str_icontains(inst_u, "APG08132") ||
                       str_icontains(inst_u, "APG06040") || str_icontains(inst_u, "APG06041") ||
                       str_icontains(svc_u, "AppleAgx")) {
                mode_tag = str_icontains(inst_u, "APG08132")
                               ? "KMDOD(AppleAgx/APG08132)"
                               : (str_icontains(inst_u, "APG06041")
                                      ? "KMDOD(AppleAgx/APG06041)"
                                      : (str_icontains(inst_u, "APG06040")
                                             ? "KMDOD(AppleAgx/APG06040)"
                                             : "KMDOD(AppleAgx/APG08112)"));
                if (prob == 0u && out_sum) {
                    out_sum->has_apg0_kmdod = TRUE;
                }
            } else if (str_icontains(svc_u, "BasicDisplay")) {
                mode_tag = "BASIC_DISPLAY";
            }

            {
                wchar_t reg_path[384];
                HKEY hk = NULL;
                _snwprintf(reg_path, 384, L"SYSTEM\\CurrentControlSet\\Enum\\%ls\\Device Parameters", inst_w);
                reg_path[383] = L'\0';
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, reg_path, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
                    DWORD sz = sizeof(DWORD);
                    if (RegQueryValueExW(hk, L"AgxPostDispW", NULL, NULL, (LPBYTE)&w, &sz) == ERROR_SUCCESS) {
                        has_kmdod_reg = TRUE;
                    }
                    sz = sizeof(DWORD); (void)RegQueryValueExW(hk, L"AgxPostDispH", NULL, NULL, (LPBYTE)&h, &sz);
                    sz = sizeof(DWORD); (void)RegQueryValueExW(hk, L"AgxPresentCount", NULL, NULL, (LPBYTE)&pres, &sz);
                    sz = sizeof(DWORD); (void)RegQueryValueExW(hk, L"AgxCommitCount", NULL, NULL, (LPBYTE)&comm, &sz);
                    sz = sizeof(DWORD); (void)RegQueryValueExW(hk, L"AgxFailDdi", NULL, NULL, (LPBYTE)&fail_ddi, &sz);
                    sz = sizeof(DWORD); (void)RegQueryValueExW(hk, L"AgxFailStatus", NULL, NULL, (LPBYTE)&fail_st, &sz);
                    RegCloseKey(hk);
                }
            }

            if (prob == 0u) {
                if (out_sum) {
                    out_sum->display_pnp_ok++;
                }
                if (io_active_displays && *io_active_displays == 0u) {
                    (*io_active_displays)++;
                }
                if (io_valid_mode) {
                    if (has_kmdod_reg && w >= 1024u && h >= 768u && fail_ddi == 0u) {
                        *io_valid_mode = TRUE;
                    } else if (str_icontains(inst_u, "APG28112") || str_icontains(inst_u, "APG28132") ||
                               str_icontains(svc_u, "AppleAgxWddm")) {
                        *io_valid_mode = TRUE;
                    }
                }
            }

            if (has_kmdod_reg) {
                diag_printf("[%s] Display-PnP [%s]: Desc=\"%s\" ID=\"%s\" Svc=%s Ver=%s Problem=%lu(%s) | Mode=%lux%lu Commits=%lu Presents=%lu FailDdi=%lu(0x%08lX)\n",
                            tag, mode_tag, desc_u[0] ? desc_u : "-", inst_u,
                            svc_u[0] ? svc_u : "-", ver_u,
                            (unsigned long)prob, cm_problem_name(prob),
                            (unsigned long)w, (unsigned long)h,
                            (unsigned long)comm, (unsigned long)pres,
                            (unsigned long)fail_ddi, (unsigned long)fail_st);
            } else {
                diag_printf("[%s] Display-PnP [%s]: Desc=\"%s\" ID=\"%s\" Svc=%s Ver=%s Problem=%lu(%s)\n",
                            tag, mode_tag, desc_u[0] ? desc_u : "-", inst_u,
                            svc_u[0] ? svc_u : "-", ver_u,
                            (unsigned long)prob, cm_problem_name(prob));
            }
        }
    }
    SetupDiDestroyDeviceInfoList(hd);
}

static DIAG_RESULT check_05_display_agx(void)
{
    DWORD dev_num;
    uint32_t active_displays = 0;
    BOOL valid_32bpp = FALSE;
    DIAG_GPU_PROBE_SUMMARY gpu_sum;

    memset(&gpu_sum, 0, sizeof(gpu_sum));
    diag_printf("\n=== [5/11] DISPLAY_AGX: Display Adapter (APG08112/APG08132/APG2*), DXGI & Vulkan ICD ===\n");

    for (dev_num = 0; dev_num < 16u; ++dev_num) {
        DISPLAY_DEVICEW dd;
        DEVMODEW dm;
        char name_u[64];
        char str_u[256];
        char id_u[256];

        memset(&dd, 0, sizeof(dd));
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(NULL, dev_num, &dd, 0)) {
            break;
        }
        if ((dd.StateFlags & DISPLAY_DEVICE_ACTIVE) == 0 &&
            (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0 &&
            dev_num > 0) {
            continue;
        }

        wide_to_utf8(dd.DeviceName, name_u, sizeof(name_u));
        wide_to_utf8(dd.DeviceString, str_u, sizeof(str_u));
        wide_to_utf8(dd.DeviceID, id_u, sizeof(id_u));

        memset(&dm, 0, sizeof(dm));
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
            active_displays++;
            if (dm.dmBitsPerPel == 32u && dm.dmPelsWidth >= 1024u && dm.dmPelsHeight >= 768u) {
                valid_32bpp = TRUE;
            }
            diag_printf("[DISPLAY] %s: Adapter=\"%s\" Flags=0x%08lX | Mode=%lux%lu %lu-bpp @ %lu Hz | ID=\"%s\"\n",
                        name_u, str_u, (unsigned long)dd.StateFlags,
                        (unsigned long)dm.dmPelsWidth,
                        (unsigned long)dm.dmPelsHeight,
                        (unsigned long)dm.dmBitsPerPel,
                        (unsigned long)dm.dmDisplayFrequency,
                        id_u[0] ? id_u : "-");
        } else {
            diag_printf("[DISPLAY] %s: Adapter=\"%s\" Flags=0x%08lX (EnumDisplaySettings failed)\n",
                        name_u, str_u, (unsigned long)dd.StateFlags);
        }
    }

    /* Always inspect Display class PnP (distinguishes APG28112 AppleAgxWddm vs
     * APG08112 AppleAgx KMDOD and also provides Session-0 coverage under VLink). */
    diag_probe_display_pnp("DISPLAY", &active_displays, &valid_32bpp, &gpu_sum);
    diag_probe_dxgi_and_d3d11("DISPLAY", &gpu_sum);
    diag_probe_vulkan_icds("DISPLAY", &gpu_sum);

    diag_printf("[DISPLAY] Summary: stack=%s dxgi_hw=%u dxgi_sw=%u d3d11_hw=%s vk_asahi_d3dkmt=%s(file=%s) vk_enabled=%u\n",
                gpu_sum.has_apg2_wddm ? "WDDM-3D(APG28112)" :
                (gpu_sum.has_apg0_kmdod ? "KMDOD(APG08112)" : "BASIC/OTHER"),
                gpu_sum.dxgi_hw_adapters, gpu_sum.dxgi_sw_adapters,
                gpu_sum.d3d11_hw_ok ? d3d_feature_level_name(gpu_sum.d3d11_hw_fl) : "no/session0",
                gpu_sum.vk_asahi_d3dkmt_reg ? "REG" : "ABSENT",
                gpu_sum.vk_asahi_d3dkmt_file ? "OK" : "MISSING",
                gpu_sum.vk_enabled_count);

    if (active_displays == 0) {
        diag_printf("[DISPLAY] No active display adapters reported\n");
        return DIAG_FAIL;
    }
    return valid_32bpp ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [6/11] AUDIO_OUT: \\.\AppleAudioDiag Status & -24 dBFS 440 Hz Q31 Test Chime
 * ========================================================================== */

static const char *cs42l84_jack_name(uint8_t state)
{
    switch (state) {
        case 0:  return "UNPLUGGED";
        case 1:  return "HEADPHONE";
        case 2:  return "HEADSET_TRRS";
        case 3:  return "LINE_OUT";
        default: return "UNKNOWN";
    }
}

static DIAG_RESULT check_06_audio_out(void)
{
    HANDLE h;
    APPLE_AUDIO_DIAG_STATUS_OUT st;
    DWORD bytes_ret = 0;
    BOOL status_ok = FALSE;
    BOOL tone_ok = FALSE;

    diag_printf("\n=== [6/11] AUDIO_OUT: AppleAudioDiag Status & Safe Q31 Test Chime ===\n");

    h = CreateFileW(L"\\\\.\\AppleAudioDiag",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[AUDIO_OUT] Failed to open \\\\.\\AppleAudioDiag (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&st, 0, sizeof(st));
    if (DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_STATUS,
                        NULL, 0, &st, sizeof(st), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(st)) {
        status_ok = TRUE;
        diag_printf("[AUDIO_OUT] Status v%u: admac_sio=%u admac_aop=%u el2_valid=%u aop_status=0x%08X aop_mic_ctrl=0x%08X\n",
                    st.version, st.admac_sio_ready, st.admac_aop_ready,
                    st.el2_ctrl_valid, st.aop_status, st.aop_mic_ctrl);
        diag_printf("[AUDIO_OUT] SN012776 (%u amps): rev=[%02X %02X %02X %02X] pwr=[%02X %02X %02X %02X] Q31_DSP=%u faults=0x%08X\n",
                    (unsigned)st.speaker_count,
                    st.sn012776_rev[0], st.sn012776_rev[1], st.sn012776_rev[2], st.sn012776_rev[3],
                    st.sn012776_pwr[0], st.sn012776_pwr[1], st.sn012776_pwr[2], st.sn012776_pwr[3],
                    (unsigned)st.dsp_q31_active, st.dsp_fault_flags);
        diag_printf("[AUDIO_OUT] CS42L84: DEVID=%02X%02X%02X%02X%02X%02X Jack=%u(%s) OutRoute=%s CapRoute=%s\n",
                    st.cs42l84_devid[0], st.cs42l84_devid[1], st.cs42l84_devid[2],
                    st.cs42l84_devid[3], st.cs42l84_devid[4], st.cs42l84_devid[5],
                    (unsigned)st.cs42l84_jack_state, cs42l84_jack_name(st.cs42l84_jack_state),
                    (st.active_out_route == 0u) ? "SPEAKERS" : "HEADPHONE",
                    (st.active_cap_route == 0u) ? "AOP_DMIC" : "HEADSET_TRRS");
    } else {
        diag_printf("[AUDIO_OUT] IOCTL_APPLE_AUDIO_DIAG_STATUS failed (err=%lu, bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
    }

    if (!g_opt_no_tone) {
        APPLE_AUDIO_DIAG_TONE_IN req;
        APPLE_AUDIO_DIAG_TONE_OUT resp;
        memset(&req, 0, sizeof(req));
        memset(&resp, 0, sizeof(resp));
        req.duration_ms = 200u;
        req.freq_hz     = 440u;
        req.route       = 0u; /* speakers */

        diag_printf("[AUDIO_OUT] Playing safe -24 dBFS 200ms 440Hz soft-ramped chime...\n");
        if (DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_TEST_TONE,
                            &req, sizeof(req), &resp, sizeof(resp), &bytes_ret, NULL) &&
            bytes_ret >= sizeof(resp)) {
            tone_ok = (resp.status == 0 && resp.dsp_fault_flags == 0u);
            diag_printf("[AUDIO_OUT] TestTone: status=%ld frames=%u peak_q31_woofer=%ld peak_q31_tweeter=%ld faults=0x%08X dma=%u muted_after=%u\n",
                        (long)resp.status, resp.frames_generated,
                        (long)resp.peak_q31_woofer, (long)resp.peak_q31_tweeter,
                        resp.dsp_fault_flags, (unsigned)resp.dma_submitted,
                        (unsigned)resp.hw_muted_after);
        } else {
            diag_printf("[AUDIO_OUT] IOCTL_APPLE_AUDIO_DIAG_TEST_TONE failed (err=%lu, bytes=%lu)\n",
                        GetLastError(), (unsigned long)bytes_ret);
        }
    } else {
        diag_printf("[AUDIO_OUT] Test tone skipped (--no-tone)\n");
        tone_ok = TRUE;
    }

    CloseHandle(h);
    if (!status_ok) {
        return DIAG_FAIL;
    }
    return (tone_ok && st.dsp_fault_flags == 0u) ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [7/11] AUDIO_MIC: \\.\AppleAudioDiag 300ms AOP 3-Mic DMIC Capture
 * ========================================================================== */

static DIAG_RESULT check_07_audio_mic(void)
{
    HANDLE h;
    APPLE_AUDIO_DIAG_MIC_IN req;
    APPLE_AUDIO_DIAG_MIC_OUT resp;
    DWORD bytes_ret = 0;

    diag_printf("\n=== [7/11] AUDIO_MIC: AOP 3-Mic DMIC Capture & PCM16 Statistics ===\n");

    h = CreateFileW(L"\\\\.\\AppleAudioDiag",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[AUDIO_MIC] Failed to open \\\\.\\AppleAudioDiag (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.duration_ms = 300u;
    req.source      = 0u; /* AOP 3-mic DMIC */

    if (DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_CAPTURE_MIC,
                        &req, sizeof(req), &resp, sizeof(resp), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(resp)) {
        diag_printf("[AUDIO_MIC] status=%ld aop_mic_ready=%u dma_frames_captured=%u nonzero_samples=%u\n",
                    (long)resp.status, (unsigned)resp.aop_mic_ready,
                    resp.dma_frames_captured, resp.nonzero_samples);
        diag_printf("[AUDIO_MIC] peak_pcm16=%ld rms_pcm16=%ld dc_offset=%ld\n",
                    (long)resp.peak_pcm16, (long)resp.rms_pcm16, (long)resp.dc_offset_pcm16);
        diag_printf("[AUDIO_MIC] samples[0..7]=%d, %d, %d, %d, %d, %d, %d, %d\n",
                    (int)resp.samples_preview[0], (int)resp.samples_preview[1],
                    (int)resp.samples_preview[2], (int)resp.samples_preview[3],
                    (int)resp.samples_preview[4], (int)resp.samples_preview[5],
                    (int)resp.samples_preview[6], (int)resp.samples_preview[7]);
        CloseHandle(h);
        if (resp.status != 0) {
            return DIAG_WARN;
        }
        return (resp.dma_frames_captured > 0u && resp.nonzero_samples > 0u) ? DIAG_PASS : DIAG_WARN;
    }

    diag_printf("[AUDIO_MIC] IOCTL_APPLE_AUDIO_DIAG_CAPTURE_MIC failed (err=%lu, bytes=%lu)\n",
                GetLastError(), (unsigned long)bytes_ret);
    CloseHandle(h);
    return DIAG_FAIL;
}

/* ==========================================================================
 * [8/11] CAMERA_ISP: AppleCamera Caps, FW Diag, Stream & Frame Dump
 * ========================================================================== */

static const char *isp_fmt_name(uint32_t fmt)
{
    switch (fmt) {
        case APPLE_ISP_FMT_NV12:   return "NV12";
        case APPLE_ISP_FMT_YUY2:   return "YUY2";
        case APPLE_ISP_FMT_BGRA32: return "BGRA32";
        default:                   return "UNKNOWN";
    }
}

static BOOL camera_path_is_excluded(const char *path_u)
{
    return str_icontains(path_u, "apa0") ||
           str_icontains(path_u, "applemiccapture");
}

static BOOL camera_path_is_preferred(const char *path_u)
{
    return str_icontains(path_u, "apc0") ||
           str_icontains(path_u, "appl000b") ||
           str_icontains(path_u, "applecamera");
}

static HANDLE open_camera_interface_by_guid(const GUID *guid,
                                            DWORD access,
                                            char *out_path_utf8,
                                            size_t out_path_cap)
{
    HDEVINFO hdev;
    int pass;

    if (out_path_utf8 && out_path_cap > 0) {
        out_path_utf8[0] = '\0';
    }

    hdev = SetupDiGetClassDevsW(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    /* Pass 0: prefer AppleCamera paths (apc08112 / appl000b / applecamera).
     * Pass 1: fallback to any remaining non-excluded device interface. */
    for (pass = 0; pass < 2; ++pass) {
        SP_DEVICE_INTERFACE_DATA if_data;
        DWORD idx;

        memset(&if_data, 0, sizeof(if_data));
        if_data.cbSize = sizeof(if_data);

        for (idx = 0; SetupDiEnumDeviceInterfaces(hdev, NULL, guid, idx, &if_data); ++idx) {
            DWORD req_size = 0;
            PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
            char path_u[512];
            BOOL preferred;
            HANDLE h = INVALID_HANDLE_VALUE;

            (void)SetupDiGetDeviceInterfaceDetailW(hdev, &if_data, NULL, 0, &req_size, NULL);
            if (req_size == 0 || req_size > 65536u) {
                continue;
            }
            detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, req_size);
            if (!detail) {
                continue;
            }
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (SetupDiGetDeviceInterfaceDetailW(hdev, &if_data, detail, req_size, NULL, NULL)) {
                wide_to_utf8(detail->DevicePath, path_u, sizeof(path_u));
                if (camera_path_is_excluded(path_u)) {
                    if (pass == 0) {
                        diag_printf("[CAMERA] Skipping audio capture interface: %s\n", path_u);
                    }
                    HeapFree(GetProcessHeap(), 0, detail);
                    continue;
                }
                preferred = camera_path_is_preferred(path_u);
                if ((pass == 0 && preferred) || (pass == 1 && !preferred)) {
                    h = CreateFileW(detail->DevicePath,
                                    access,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL,
                                    OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL,
                                    NULL);
                    if (h != INVALID_HANDLE_VALUE) {
                        if (out_path_utf8 && out_path_cap > 0) {
                            strncpy(out_path_utf8, path_u, out_path_cap - 1);
                            out_path_utf8[out_path_cap - 1] = '\0';
                        }
                        HeapFree(GetProcessHeap(), 0, detail);
                        SetupDiDestroyDeviceInfoList(hdev);
                        return h;
                    }
                }
            }
            HeapFree(GetProcessHeap(), 0, detail);
        }
    }

    SetupDiDestroyDeviceInfoList(hdev);
    return INVALID_HANDLE_VALUE;
}

static DIAG_RESULT check_08_camera_isp(void)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    char dev_path[512] = "";
    APPCAM_CAPS caps;
    APPCAM_FW_DIAG fw;
    APPCAM_START_STREAM_REQ start_req;
    DWORD bytes_ret = 0;
    BOOL got_caps = FALSE;
    BOOL got_fw_diag = FALSE;
    BOOL fw_ready = FALSE;
    BOOL started = FALSE;
    BOOL got_frame = FALSE;

    diag_printf("\n=== [8/11] CAMERA_ISP: AppleCamera ISP Caps, FW Diag & Live Frame Capture ===\n");

    /* 1. Try the dedicated \\.\AppleCamera symbolic link FIRST to avoid
     *    colliding with AppleAudio (APA08112) KSCATEGORY_CAPTURE mic interfaces. */
    h = CreateFileW(L"\\\\.\\AppleCamera",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        strcpy(dev_path, "\\\\.\\AppleCamera");
    }
    /* 2. Fall back to SetupDi device interfaces, filtering out audio mic paths
     *    (apa08112 / applemiccapture) and preferring apc08112 / appl000b / applecamera. */
    if (h == INVALID_HANDLE_VALUE) {
        h = open_camera_interface_by_guid(&ASIWIN_GUID_APPCAM_CONTROL,
                                          GENERIC_READ | GENERIC_WRITE,
                                          dev_path, sizeof(dev_path));
    }
    if (h == INVALID_HANDLE_VALUE) {
        h = open_camera_interface_by_guid(&ASIWIN_GUID_KSCATEGORY_VIDEO_CAMERA,
                                          GENERIC_READ | GENERIC_WRITE,
                                          dev_path, sizeof(dev_path));
    }
    if (h == INVALID_HANDLE_VALUE) {
        h = open_camera_interface_by_guid(&ASIWIN_GUID_KSCATEGORY_CAPTURE,
                                          GENERIC_READ | GENERIC_WRITE,
                                          dev_path, sizeof(dev_path));
    }
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[CAMERA] Failed to open AppleCamera interface (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    diag_printf("[CAMERA] Opened: %s\n", dev_path);

    /* 1. GET_CAPS */
    memset(&caps, 0, sizeof(caps));
    if (DeviceIoControl(h, IOCTL_APPCAM_GET_CAPS, NULL, 0,
                        &caps, sizeof(caps), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(caps)) {
        got_caps = TRUE;
        caps.SocName[sizeof(caps.SocName) - 1] = '\0';
        caps.SensorDesc[sizeof(caps.SensorDesc) - 1] = '\0';
        diag_printf("[CAMERA] Caps: SoC=%s (0x%04X) Gen=H%u Sensor=\"%s\" (%u MP)\n",
                    caps.SocName, caps.ChipId, caps.FwGen, caps.SensorDesc, caps.SensorMegapixels);
        diag_printf("[CAMERA] Mode: Max=%ux%u@%u Active=%ux%u@%u Fmt=%s Flags=0x%08X (FwReady=%u Streaming=%u) Done=%llu Drop=%llu\n",
                    caps.MaxWidth, caps.MaxHeight, caps.MaxFps,
                    caps.ActiveWidth, caps.ActiveHeight, caps.ActiveFps,
                    isp_fmt_name(caps.ActiveOutputFormat), caps.Flags,
                    (caps.Flags & APPCAM_CAPS_FLAG_FW_READY) ? 1u : 0u,
                    (caps.Flags & APPCAM_CAPS_FLAG_STREAMING) ? 1u : 0u,
                    (unsigned long long)caps.FramesCompleted,
                    (unsigned long long)caps.FramesDropped);
    } else {
        diag_printf("[CAMERA] IOCTL_APPCAM_GET_CAPS failed (err=%lu, bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
    }

    /* 2. GET_FW_DIAG */
    memset(&fw, 0, sizeof(fw));
    bytes_ret = 0;
    if (DeviceIoControl(h, IOCTL_APPCAM_GET_FW_DIAG, NULL, 0,
                        &fw, sizeof(fw), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(fw)) {
        got_fw_diag = TRUE;
        fw.StateName[sizeof(fw.StateName) - 1] = '\0';
        fw.BoardId[sizeof(fw.BoardId) - 1] = '\0';
        diag_printf("[CAMERA] FW Diag: State=%u(%s) FwPresent=%u FwValid=%u Size=%uB CRC=0x%08X Err=%ld\n",
                    fw.FwState, fw.StateName[0] ? fw.StateName : "unknown",
                    fw.FwPresent, fw.FwValid,
                    fw.FwSizeBytes, fw.FwCrc32, (long)fw.FwErrorCode);
        diag_printf("[CAMERA] Cal Diag: Present=%u Valid=%u Size=%uB CalErr=%ld Board=%s Native=%ux%u@%u Q(push=%llu pop=%llu drop=%llu)\n",
                    fw.CalPresent, fw.CalValid, fw.CalSizeBytes, (long)fw.CalErrorCode,
                    fw.BoardId[0] ? fw.BoardId : "-",
                    fw.SensorNativeWidth, fw.SensorNativeHeight, fw.SensorMaxFps,
                    (unsigned long long)fw.QueuePushed,
                    (unsigned long long)fw.QueuePopped,
                    (unsigned long long)(fw.QueueOverrunDrops + fw.QueueErrorDrops));
    } else {
        diag_printf("[CAMERA] IOCTL_APPCAM_GET_FW_DIAG failed (err=%lu, bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
    }

    if (!got_caps || !got_fw_diag) {
        diag_printf("[CAMERA] Driver/IOCTL verification failed (got_caps=%u got_fw_diag=%u)\n",
                    got_caps ? 1u : 0u, got_fw_diag ? 1u : 0u);
        CloseHandle(h);
        return DIAG_FAIL;
    }

    fw_ready = (fw.FwPresent != 0u && fw.FwValid != 0u) ||
               ((caps.Flags & APPCAM_CAPS_FLAG_FW_READY) != 0u);
    if (!fw_ready) {
        diag_printf("[CAMERA] Driver IOCTLs healthy (GET_CAPS + GET_FW_DIAG OK), but ISP firmware absent/not staged (State=%u(%s) FwPresent=%u FwValid=%u FwErr=%ld) -> WARN\n",
                    fw.FwState, fw.StateName[0] ? fw.StateName : "unknown",
                    fw.FwPresent, fw.FwValid, (long)fw.FwErrorCode);
        CloseHandle(h);
        return DIAG_WARN;
    }

    /* 3. START_STREAM -> READ_FRAME -> STOP_STREAM */
    memset(&start_req, 0, sizeof(start_req));
    start_req.StructSize   = sizeof(start_req);
    start_req.Width        = 0u; /* negotiated default */
    start_req.Height       = 0u;
    start_req.Fps          = 0u;
    start_req.OutputFormat = APPLE_ISP_FMT_NV12;

    if (DeviceIoControl(h, IOCTL_APPCAM_START_STREAM,
                        &start_req, sizeof(start_req), NULL, 0, &bytes_ret, NULL)) {
        started = TRUE;
        diag_printf("[CAMERA] START_STREAM succeeded; polling READ_FRAME (up to 2.0s)...\n");

        /* Allocate 12 MiB buffer (sufficient for 1080p NV12/YUY2/BGRA32 + header) */
        {
            const SIZE_T frame_buf_size = (SIZE_T)(12u * 1024u * 1024u);
            uint8_t *frame_buf = (uint8_t *)VirtualAlloc(NULL, frame_buf_size,
                                                         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (frame_buf) {
                uint32_t attempt;
                for (attempt = 0; attempt < 20u; ++attempt) {
                    bytes_ret = 0;
                    if (DeviceIoControl(h, IOCTL_APPCAM_READ_FRAME,
                                        NULL, 0, frame_buf, (DWORD)frame_buf_size, &bytes_ret, NULL) &&
                        bytes_ret >= sizeof(APPCAM_FRAME_HEADER)) {
                        const APPCAM_FRAME_HEADER *hdr = (const APPCAM_FRAME_HEADER *)frame_buf;
                        const uint8_t *payload = frame_buf + sizeof(APPCAM_FRAME_HEADER);
                        size_t avail = bytes_ret - sizeof(APPCAM_FRAME_HEADER);
                        size_t pay_len = (hdr->PayloadBytes <= avail) ? (size_t)hdr->PayloadBytes : avail;
                        size_t y_bytes = (size_t)hdr->Width * (size_t)hdr->Height;
                        uint32_t luma_min = 255u;
                        uint32_t luma_max = 0u;
                        uint64_t luma_sum = 0;
                        size_t nonzero = 0;
                        size_t i;
                        uint32_t crc;
                        FILE *fp;

                        if (y_bytes == 0 || y_bytes > pay_len) {
                            y_bytes = pay_len;
                        }
                        for (i = 0; i < y_bytes; ++i) {
                            uint8_t px = payload[i];
                            if (px < luma_min) {
                                luma_min = px;
                            }
                            if (px > luma_max) {
                                luma_max = px;
                            }
                            luma_sum += px;
                            if (px != 0u) {
                                nonzero++;
                            }
                        }
                        crc = compute_crc32(payload, pay_len);
                        got_frame = TRUE;

                        diag_printf("[CAMERA] Frame #%llu: %ux%u %s stride=%u payload=%zuB exp=%uus ISO=%u WB=%uK\n",
                                    (unsigned long long)hdr->Sequence,
                                    hdr->Width, hdr->Height,
                                    isp_fmt_name(hdr->OutputFormat),
                                    hdr->StrideBytes, pay_len,
                                    hdr->ExposureUs, hdr->IsoGain, hdr->WbTempKelvin);
                        diag_printf("[CAMERA] Luma: min=%u avg=%llu max=%u nonzero=%zu/%zu (%u.%u%%) CRC32=0x%08X\n",
                                    luma_min,
                                    (unsigned long long)(y_bytes ? (luma_sum / y_bytes) : 0ULL),
                                    luma_max,
                                    nonzero, y_bytes,
                                    (unsigned)(y_bytes ? ((nonzero * 100ULL) / y_bytes) : 0ULL),
                                    (unsigned)(y_bytes ? (((nonzero * 1000ULL) / y_bytes) % 10ULL) : 0ULL),
                                    crc);

                        fp = fopen("X:\\cam_frame.raw", "wb");
                        if (!fp) {
                            fp = fopen("cam_frame.raw", "wb");
                        }
                        if (fp) {
                            fwrite(payload, 1, pay_len, fp);
                            fclose(fp);
                            diag_printf("[CAMERA] Saved raw frame (%zu bytes) to cam_frame.raw\n", pay_len);
                        }
                        break;
                    }
                    Sleep(100);
                }
                if (!got_frame) {
                    diag_printf("[CAMERA] READ_FRAME timed out after 20 attempts (last err=%lu)\n",
                                GetLastError());
                }
                VirtualFree(frame_buf, 0, MEM_RELEASE);
            }
        }
    } else {
        diag_printf("[CAMERA] IOCTL_APPCAM_START_STREAM failed (err=%lu)\n", GetLastError());
    }

    if (started) {
        (void)DeviceIoControl(h, IOCTL_APPCAM_STOP_STREAM, NULL, 0, NULL, 0, &bytes_ret, NULL);
        diag_printf("[CAMERA] STOP_STREAM sent\n");
    }

    CloseHandle(h);
    return got_frame ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [9/11] WIFI_6: \\.\AppleWlanDiag BCM4387/4388 Status & Live Scan
 * ========================================================================== */

static const char *wlan_sec_str(uint32_t flags)
{
    if (flags & APPLE_WLAN_DIAG_SEC_WPA3_SAE) return "WPA3";
    if (flags & APPLE_WLAN_DIAG_SEC_WPA2)     return "WPA2";
    if (flags & APPLE_WLAN_DIAG_SEC_WPA)      return "WPA";
    if (flags & APPLE_WLAN_DIAG_SEC_PRIVACY)  return "WEP/PRIV";
    return "OPEN";
}

static DIAG_RESULT check_09_wifi_6(void)
{
    HANDLE h;
    APPLE_WLAN_DIAG_STATUS_OUT st;
    APPLE_WLAN_DIAG_SCAN_OUT *scan = NULL;
    DWORD bytes_ret = 0;
    BOOL status_ok = FALSE;
    BOOL scan_ok = FALSE;
    uint32_t i;

    diag_printf("\n=== [9/11] WIFI_6: AppleWlanDiag BCM4387/4388 Status & Live Scan ===\n");

    h = CreateFileW(L"\\\\.\\AppleWlanDiag",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[WIFI] Failed to open \\\\.\\AppleWlanDiag (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&st, 0, sizeof(st));
    if (DeviceIoControl(h, IOCTL_APPLE_WLAN_DIAG_STATUS,
                        NULL, 0, &st, sizeof(st), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(st)) {
        status_ok = TRUE;
        diag_printf("[WIFI] Status v%u: PCI=%04X:%04X Chip=BCM%04X fw=%u nvram=%u clm=%u txcap=%u msgbuf=%u radio=%u cached=%u err=0x%08lX\n",
                    st.version, st.vendor_id, st.device_id, st.chip_id,
                    (unsigned)st.fw_loaded, (unsigned)st.nvram_loaded,
                    (unsigned)st.clm_loaded, (unsigned)st.txcap_loaded,
                    (unsigned)st.msgbuf_ready, (unsigned)st.radio_up,
                    st.cached_bss_count, (unsigned long)st.last_error);
        diag_printf("[WIFI] MAC=%02X:%02X:%02X:%02X:%02X:%02X\n",
                    st.mac_addr[0], st.mac_addr[1], st.mac_addr[2],
                    st.mac_addr[3], st.mac_addr[4], st.mac_addr[5]);
    } else {
        diag_printf("[WIFI] IOCTL_APPLE_WLAN_DIAG_STATUS failed (err=%lu, bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
    }

    scan = (APPLE_WLAN_DIAG_SCAN_OUT *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*scan));
    if (scan) {
        if (DeviceIoControl(h, IOCTL_APPLE_WLAN_DIAG_SCAN,
                            NULL, 0, scan, (DWORD)sizeof(*scan), &bytes_ret, NULL) &&
            bytes_ret >= 8u) {
            uint32_t count = scan->bss_count;
            if (count > APPLE_WLAN_DIAG_MAX_BSSS) {
                count = APPLE_WLAN_DIAG_MAX_BSSS;
            }
            scan_ok = (scan->status == 0);
            diag_printf("[WIFI] Scan complete: bss_count=%u status=0x%08lX\n",
                        count, (unsigned long)scan->status);
            for (i = 0; i < count; ++i) {
                const APPLE_WLAN_DIAG_BSS_ENTRY *b = &scan->bss[i];
                char ssid_safe[36];
                size_t slen = b->ssid_len;
                size_t j;
                if (slen > 32u) {
                    slen = 32u;
                }
                for (j = 0; j < slen; ++j) {
                    unsigned char c = b->ssid[j];
                    ssid_safe[j] = (c >= 0x20u && c < 0x7Fu) ? (char)c : '?';
                }
                ssid_safe[slen] = '\0';
                diag_printf("[WIFI]   BSS[%02u] BSSID=%02X:%02X:%02X:%02X:%02X:%02X Ch=%3u RSSI=%4d dBm Sec=%-8s SSID=\"%s\"\n",
                            i,
                            b->bssid[0], b->bssid[1], b->bssid[2],
                            b->bssid[3], b->bssid[4], b->bssid[5],
                            (unsigned)b->channel,
                            (int)b->rssi,
                            wlan_sec_str(b->security_flags),
                            ssid_safe[0] ? ssid_safe : "<hidden>");
            }
        } else {
            diag_printf("[WIFI] IOCTL_APPLE_WLAN_DIAG_SCAN failed (err=%lu, bytes=%lu)\n",
                        GetLastError(), (unsigned long)bytes_ret);
        }
        HeapFree(GetProcessHeap(), 0, scan);
    }

    CloseHandle(h);
    if (!status_ok) {
        return DIAG_FAIL;
    }
    return (st.fw_loaded && scan_ok) ? DIAG_PASS : DIAG_WARN;
}

/* ==========================================================================
 * [10/11] BLUETOOTH: \\.\AppleBtDiag DEV_5F71/5F72 PatchRAM & HCI Status
 * ========================================================================== */

static DIAG_RESULT check_10_bluetooth(void)
{
    HANDLE h;
    APPLE_BT_DIAG_STATUS_OUT st;
    DWORD bytes_ret = 0;

    diag_printf("\n=== [10/11] BLUETOOTH: AppleBtDiag PatchRAM, HCI Reset & BD_ADDR ===\n");

    h = CreateFileW(L"\\\\.\\AppleBtDiag",
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[BT] Failed to open \\\\.\\AppleBtDiag (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&st, 0, sizeof(st));
    if (DeviceIoControl(h, IOCTL_APPLE_BT_DIAG_STATUS,
                        NULL, 0, &st, sizeof(st), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(st)) {
        diag_printf("[BT] Status v%u: PCI=%04X:%04X fw_staged=%u patchram_done=%u hci_reset_ok=%u err=0x%08lX\n",
                    st.version, st.vendor_id, st.device_id,
                    (unsigned)st.fw_staged, (unsigned)st.patchram_done,
                    (unsigned)st.hci_reset_ok, (unsigned long)st.last_error);
        diag_printf("[BT] HCI_Ver=0x%02X LMP_Subver=0x%04X BD_ADDR=%02X:%02X:%02X:%02X:%02X:%02X\n",
                    (unsigned)st.hci_version, (unsigned)st.lmp_subversion,
                    st.bd_addr[5], st.bd_addr[4], st.bd_addr[3],
                    st.bd_addr[2], st.bd_addr[1], st.bd_addr[0]);
        CloseHandle(h);
        return (st.patchram_done && st.hci_reset_ok) ? DIAG_PASS : DIAG_WARN;
    }

    diag_printf("[BT] IOCTL_APPLE_BT_DIAG_STATUS failed (err=%lu, bytes=%lu)\n",
                GetLastError(), (unsigned long)bytes_ret);
    CloseHandle(h);
    return DIAG_FAIL;
}

/* ==========================================================================
 * [11/11] TPM_USB: \\.\TPM fTPM 2.0 & XHC1 USB-C Port 1 Controller Check
 * ========================================================================== */

static DIAG_RESULT check_11_tpm_usb(void)
{
    HANDLE h_tpm;
    BOOL tpm_open = FALSE;
    BOOL tpm_pnp_ok = FALSE;
    BOOL xhc1_pnp_ok = FALSE;
    HDEVINFO hdev;
    SP_DEVINFO_DATA dev_data;
    DWORD idx;

    diag_printf("\n=== [11/11] TPM_USB: fTPM 2.0 (\\\\.\\TPM) & XHC1 USB-C Controller ===\n");

    h_tpm = CreateFileW(L"\\\\.\\TPM",
                        GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h_tpm == INVALID_HANDLE_VALUE) {
        h_tpm = CreateFileW(L"\\\\.\\TPM",
                            GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (h_tpm != INVALID_HANDLE_VALUE) {
        tpm_open = TRUE;
        diag_printf("[TPM_USB] \\\\.\\TPM handle opened successfully (fTPM 2.0 active)\n");
        CloseHandle(h_tpm);
    } else {
        diag_printf("[TPM_USB] \\\\.\\TPM open returned err=%lu (checking PnP MSFT0101)\n", GetLastError());
    }

    hdev = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hdev != INVALID_HANDLE_VALUE) {
        memset(&dev_data, 0, sizeof(dev_data));
        dev_data.cbSize = sizeof(dev_data);
        for (idx = 0; SetupDiEnumDeviceInfo(hdev, idx, &dev_data); ++idx) {
            wchar_t inst_w[512];
            char inst_u[512];
            ULONG status = 0;
            ULONG prob = 0;
            CONFIGRET cr;

            if (!SetupDiGetDeviceInstanceIdW(hdev, &dev_data, inst_w,
                                             (DWORD)(sizeof(inst_w) / sizeof(inst_w[0])), NULL)) {
                continue;
            }
            wide_to_utf8(inst_w, inst_u, sizeof(inst_u));

            if (str_icontains(inst_u, "MSFT0101")) {
                cr = CM_Get_DevNode_Status(&status, &prob, dev_data.DevInst, 0);
                diag_printf("[TPM_USB] TPM PnP: %s Status=0x%08lX Problem=%lu (%s)\n",
                            inst_u, (unsigned long)status, (unsigned long)prob,
                            (cr == CR_SUCCESS) ? cm_problem_name(prob) : "CM_ERR");
                if (cr == CR_SUCCESS && prob == 0) {
                    tpm_pnp_ok = TRUE;
                }
            }
            if (str_icontains(inst_u, "PNP0D10") || str_icontains(inst_u, "XHC1")) {
                cr = CM_Get_DevNode_Status(&status, &prob, dev_data.DevInst, 0);
                diag_printf("[TPM_USB] xHCI PnP: %s Status=0x%08lX Problem=%lu (%s)\n",
                            inst_u, (unsigned long)status, (unsigned long)prob,
                            (cr == CR_SUCCESS) ? cm_problem_name(prob) : "CM_ERR");
                if (cr == CR_SUCCESS && prob == 0) {
                    xhc1_pnp_ok = TRUE;
                }
            }
        }
        SetupDiDestroyDeviceInfoList(hdev);
    }

    if ((tpm_open || tpm_pnp_ok) && xhc1_pnp_ok) {
        return DIAG_PASS;
    }
    if (tpm_open || tpm_pnp_ok || xhc1_pnp_ok) {
        return DIAG_WARN;
    }
    return DIAG_FAIL;
}

/* ==========================================================================
 * Entry Point & Dispatcher
 * ========================================================================== */

typedef struct _DIAG_CHECK_DESC {
    uint32_t     id;
    const char  *name;
    DIAG_RESULT (*fn)(void);
} DIAG_CHECK_DESC;

static const DIAG_CHECK_DESC g_checks[] = {
    {  1u, "PNP",         check_01_pnp         },
    {  2u, "STORAGE",     check_02_storage     },
    {  3u, "SENSORS_HID", check_03_sensors_hid },
    {  4u, "POWER_BL_PD", check_04_power_bl_pd },
    {  5u, "DISPLAY_AGX", check_05_display_agx },
    {  6u, "AUDIO_OUT",   check_06_audio_out   },
    {  7u, "AUDIO_MIC",   check_07_audio_mic   },
    {  8u, "CAMERA_ISP",  check_08_camera_isp  },
    {  9u, "WIFI_6",      check_09_wifi_6      },
    { 10u, "BLUETOOTH",   check_10_bluetooth   },
    { 11u, "TPM_USB",     check_11_tpm_usb     }
};

/* ==========================================================================
 * Wave 22 Live Hardware Media & Radio Stress Test + 4 KiB RAM Page Exporter
 * ========================================================================== */

#define ASW_MNF_MAGIC_STR   "ASWMNF01"
#define ASW_PAG_MAGIC_STR   "ASWPAG01"
#define ASW_SESSION_TAG     0x57415622u
#define ASW_MAX_EXPORT_FILES 16u
#define ASW_PAGE_SIZE       4096u
#define ASW_PAGE_HDR_SIZE   32u
#define ASW_PAGE_PAYLOAD    (ASW_PAGE_SIZE - ASW_PAGE_HDR_SIZE)

#pragma pack(push, 1)
typedef struct _ASW_MANIFEST_ENTRY {
    uint32_t file_id;
    uint32_t total_bytes;
    uint32_t total_pages;
    uint32_t file_crc32;
    char     filename[48];
} ASW_MANIFEST_ENTRY;

typedef struct _ASW_MANIFEST_PAGE {
    char               magic[8];
    uint32_t           session_tag;
    uint32_t           file_count;
    uint32_t           total_data_pages;
    uint32_t           header_crc32;
    uint32_t           reserved[2];
    ASW_MANIFEST_ENTRY entries[ASW_MAX_EXPORT_FILES];
} ASW_MANIFEST_PAGE;

typedef struct _ASW_DATA_PAGE_HDR {
    char     magic[8];
    uint32_t session_tag;
    uint32_t file_id;
    uint32_t page_idx;
    uint32_t total_pages;
    uint32_t payload_len;
    uint32_t payload_crc32;
} ASW_DATA_PAGE_HDR;
#pragma pack(pop)

C_ASSERT(sizeof(ASW_MANIFEST_ENTRY) == 64);
C_ASSERT(sizeof(ASW_DATA_PAGE_HDR) == 32);

typedef struct _ASW_EXPORT_ITEM {
    uint32_t  file_id;
    char      filename[48];
    uint8_t  *data;
    size_t    size;
    BOOL      owned;
} ASW_EXPORT_ITEM;

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static uint32_t isqrt_u64(uint64_t x)
{
    uint64_t op = x;
    uint64_t res = 0;
    uint64_t one = 1ULL << 62;
    while (one > op) {
        one >>= 2;
    }
    while (one != 0) {
        if (op >= res + one) {
            op -= res + one;
            res = (res >> 1) + one;
        } else {
            res >>= 1;
        }
        one >>= 2;
    }
    return (uint32_t)res;
}

static uint8_t *read_entire_file(const char *path, size_t *out_size)
{
    FILE *fp;
    long fsz;
    uint8_t *buf;
    size_t nread;

    if (out_size) {
        *out_size = 0;
    }
    fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    fsz = ftell(fp);
    if (fsz <= 0 || fsz > (32L * 1024L * 1024L)) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, (size_t)fsz);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    nread = fread(buf, 1, (size_t)fsz, fp);
    fclose(fp);
    if (nread != (size_t)fsz) {
        HeapFree(GetProcessHeap(), 0, buf);
        return NULL;
    }
    if (out_size) {
        *out_size = nread;
    }
    return buf;
}

static BOOL parse_wav_pcm16_stereo(const uint8_t *wav, size_t wav_len,
                                   const int16_t **out_pcm, uint32_t *out_frames,
                                   uint32_t *out_sr)
{
    size_t pos = 12u;
    uint16_t audio_fmt = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint32_t sr = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_bytes = 0;

    if (!wav || wav_len < 44u ||
        memcmp(wav, "RIFF", 4) != 0 ||
        memcmp(wav + 8, "WAVE", 4) != 0) {
        return FALSE;
    }

    while (pos + 8u <= wav_len) {
        uint32_t chunk_sz = read_le32(wav + pos + 4u);
        size_t payload_off = pos + 8u;
        if (payload_off + chunk_sz > wav_len) {
            break;
        }
        if (memcmp(wav + pos, "fmt ", 4) == 0 && chunk_sz >= 16u) {
            audio_fmt = read_le16(wav + payload_off + 0u);
            channels  = read_le16(wav + payload_off + 2u);
            sr        = read_le32(wav + payload_off + 4u);
            bits      = read_le16(wav + payload_off + 14u);
        } else if (memcmp(wav + pos, "data", 4) == 0) {
            data_ptr   = wav + payload_off;
            data_bytes = chunk_sz;
            break;
        }
        pos = payload_off + chunk_sz + (chunk_sz & 1u);
    }

    if (audio_fmt != 1u || channels != 2u || bits != 16u || sr == 0u ||
        !data_ptr || data_bytes < 4u) {
        return FALSE;
    }

    *out_pcm    = (const int16_t *)data_ptr;
    *out_frames = data_bytes / 4u;
    *out_sr     = sr;
    return TRUE;
}

static uint8_t *build_mono_wav_buffer(const int16_t *samples, uint32_t frames,
                                      uint32_t sample_rate, size_t *out_len)
{
    uint32_t data_bytes = frames * 2u;
    uint32_t total_bytes = 44u + data_bytes;
    uint8_t *buf;

    if (out_len) {
        *out_len = 0;
    }
    buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, total_bytes);
    if (!buf) {
        return NULL;
    }
    memcpy(buf + 0,  "RIFF", 4);
    write_le32(buf + 4, 36u + data_bytes);
    memcpy(buf + 8,  "WAVE", 4);
    memcpy(buf + 12, "fmt ", 4);
    write_le32(buf + 16, 16u);
    write_le16(buf + 20, 1u);               /* PCM */
    write_le16(buf + 22, 1u);               /* 1 channel (mono) */
    write_le32(buf + 24, sample_rate);
    write_le32(buf + 28, sample_rate * 2u); /* byte rate */
    write_le16(buf + 32, 2u);               /* block align */
    write_le16(buf + 34, 16u);              /* bits per sample */
    memcpy(buf + 36, "data", 4);
    write_le32(buf + 40, data_bytes);
    if (data_bytes > 0u && samples) {
        memcpy(buf + 44, samples, data_bytes);
    }
    if (out_len) {
        *out_len = total_bytes;
    }
    return buf;
}

static void *pack_ram_export_bundle(const ASW_EXPORT_ITEM *items, uint32_t count,
                                    uint32_t *out_total_pages, size_t *out_total_bytes)
{
    uint32_t total_data_pages = 0;
    uint32_t i;
    size_t total_bytes;
    uint8_t *base;
    ASW_MANIFEST_PAGE *mnf;
    uint32_t cur_page = 1u;

    if (out_total_pages) {
        *out_total_pages = 0;
    }
    if (out_total_bytes) {
        *out_total_bytes = 0;
    }
    if (!items || count == 0u || count > ASW_MAX_EXPORT_FILES) {
        return NULL;
    }

    for (i = 0; i < count; ++i) {
        uint32_t np = (items[i].size > 0u)
            ? (uint32_t)((items[i].size + ASW_PAGE_PAYLOAD - 1u) / ASW_PAGE_PAYLOAD)
            : 1u;
        total_data_pages += np;
    }

    total_bytes = (size_t)(1u + total_data_pages) * ASW_PAGE_SIZE;
    base = (uint8_t *)VirtualAlloc(NULL, total_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!base) {
        return NULL;
    }

    mnf = (ASW_MANIFEST_PAGE *)base;
    memset(mnf, 0, ASW_PAGE_SIZE);
    memcpy(mnf->magic, ASW_MNF_MAGIC_STR, 8);
    mnf->session_tag      = ASW_SESSION_TAG;
    mnf->file_count       = count;
    mnf->total_data_pages = total_data_pages;

    for (i = 0; i < count; ++i) {
        uint32_t np = (items[i].size > 0u)
            ? (uint32_t)((items[i].size + ASW_PAGE_PAYLOAD - 1u) / ASW_PAGE_PAYLOAD)
            : 1u;
        uint32_t p;

        mnf->entries[i].file_id     = items[i].file_id;
        mnf->entries[i].total_bytes = (uint32_t)items[i].size;
        mnf->entries[i].total_pages = np;
        mnf->entries[i].file_crc32  = compute_crc32(items[i].data, items[i].size);
        strncpy(mnf->entries[i].filename, items[i].filename, sizeof(mnf->entries[i].filename) - 1u);

        for (p = 0; p < np; ++p) {
            uint8_t *page_ptr = base + ((size_t)cur_page * ASW_PAGE_SIZE);
            ASW_DATA_PAGE_HDR *hdr = (ASW_DATA_PAGE_HDR *)page_ptr;
            size_t off = (size_t)p * ASW_PAGE_PAYLOAD;
            size_t rem = (off < items[i].size) ? (items[i].size - off) : 0u;
            uint32_t plen = (rem > ASW_PAGE_PAYLOAD) ? ASW_PAGE_PAYLOAD : (uint32_t)rem;
            if (plen == 0u) {
                plen = 1u;
            }
            memset(page_ptr, 0, ASW_PAGE_SIZE);
            memcpy(hdr->magic, ASW_PAG_MAGIC_STR, 8);
            hdr->session_tag   = ASW_SESSION_TAG;
            hdr->file_id       = items[i].file_id;
            hdr->page_idx      = p;
            hdr->total_pages   = np;
            hdr->payload_len   = plen;
            if (rem > 0u) {
                memcpy(page_ptr + ASW_PAGE_HDR_SIZE, items[i].data + off, plen);
            }
            hdr->payload_crc32 = compute_crc32(page_ptr + ASW_PAGE_HDR_SIZE, plen);
            cur_page++;
        }
    }

    mnf->header_crc32 = compute_crc32((const uint8_t *)mnf->entries,
                                      (size_t)count * sizeof(ASW_MANIFEST_ENTRY));

    if (out_total_pages) {
        *out_total_pages = total_data_pages;
    }
    if (out_total_bytes) {
        *out_total_bytes = total_bytes;
    }
    return base;
}

static DIAG_RESULT hwtest_01_audio_music_and_mic(ASW_EXPORT_ITEM *exports, uint32_t *export_count)
{
    uint8_t *wav_raw = NULL;
    size_t wav_len = 0;
    const int16_t *pcm_stereo = NULL;
    uint32_t total_frames = 0;
    uint32_t sr = 0;
    HANDLE h = INVALID_HANDLE_VALUE;
    APPLE_AUDIO_DIAG_STATUS_OUT st;
    APPLE_AUDIO_DIAG_DUPLEX_START_IN dstart_in;
    APPLE_AUDIO_DIAG_DUPLEX_START_OUT dstart_out;
    APPLE_AUDIO_DIAG_DUPLEX_STEP_IN *step_in = NULL;
    APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT *step_out = NULL;
    APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT dstop_out;
    int16_t *mic_buf = NULL;
    uint32_t mic_cap = 0;
    uint32_t mic_frames = 0;
    DWORD bytes_ret = 0;
    uint32_t offset = 0;
    uint32_t step_idx = 0;
    int32_t max_woofer = 0;
    int32_t max_tweeter = 0;
    int32_t max_rx_peak = 0;
    uint32_t total_rx_nonzero = 0;
    uint32_t max_faults = 0;
    BOOL started = FALSE;
    BOOL ok = FALSE;

    diag_printf("\n=== [HWTEST 1/4] AUDIO FULL-DUPLEX: 15s Music @ %u%% Vol + Simultaneous 3-Mic Rec ===\n",
                (unsigned)g_opt_vol_pct);

    wav_raw = read_entire_file(g_opt_wav_path, &wav_len);
    if (!wav_raw) {
        diag_printf("[HWTEST-AUDIO] Failed to read WAV file: %s\n", g_opt_wav_path);
        return DIAG_FAIL;
    }
    if (!parse_wav_pcm16_stereo(wav_raw, wav_len, &pcm_stereo, &total_frames, &sr)) {
        diag_printf("[HWTEST-AUDIO] Invalid WAV format in %s (%zu bytes)\n", g_opt_wav_path, wav_len);
        HeapFree(GetProcessHeap(), 0, wav_raw);
        return DIAG_FAIL;
    }
    diag_printf("[HWTEST-AUDIO] Loaded %s: %u frames (%u.%us) @ %u Hz stereo PCM16\n",
                g_opt_wav_path, total_frames, total_frames / sr,
                ((total_frames % sr) * 10u) / sr, sr);

    h = CreateFileW(L"\\\\.\\AppleAudioDiag",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[HWTEST-AUDIO] Failed to open \\\\.\\AppleAudioDiag (err=%lu)\n", GetLastError());
        HeapFree(GetProcessHeap(), 0, wav_raw);
        return DIAG_FAIL;
    }

    memset(&st, 0, sizeof(st));
    if (DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_STATUS, NULL, 0, &st, sizeof(st), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(st)) {
        diag_printf("[HWTEST-AUDIO] Pre-Status: SN012776 rev=[%02X %02X %02X %02X] pwr=[%02X %02X %02X %02X] Q31=%u faults=0x%08X aop_mic_ctrl=0x%08X\n",
                    st.sn012776_rev[0], st.sn012776_rev[1], st.sn012776_rev[2], st.sn012776_rev[3],
                    st.sn012776_pwr[0], st.sn012776_pwr[1], st.sn012776_pwr[2], st.sn012776_pwr[3],
                    (unsigned)st.dsp_q31_active, st.dsp_fault_flags, st.aop_mic_ctrl);
    }

    memset(&dstart_in, 0, sizeof(dstart_in));
    memset(&dstart_out, 0, sizeof(dstart_out));
    dstart_in.sample_rate_hz = sr;
    dstart_in.volume_pct     = g_opt_vol_pct;
    dstart_in.route          = 0u; /* speakers */

    if (!DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_DUPLEX_START,
                         &dstart_in, sizeof(dstart_in),
                         &dstart_out, sizeof(dstart_out), &bytes_ret, NULL) ||
        bytes_ret < sizeof(dstart_out)) {
        diag_printf("[HWTEST-AUDIO] DUPLEX_START IOCTL failed (err=%lu bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
        CloseHandle(h);
        HeapFree(GetProcessHeap(), 0, wav_raw);
        return DIAG_FAIL;
    }

    diag_printf("[HWTEST-AUDIO] DUPLEX_START: status=%ld aop_mic=%u tx_ch=%u rx_ch=%u faults=0x%08X amp_pwr=0x%08X\n",
                (long)dstart_out.status, dstart_out.aop_mic_ready,
                dstart_out.tx_channels, dstart_out.rx_channels,
                dstart_out.dsp_fault_flags, dstart_out.amp_pwr_packed);

    if (dstart_out.status != 0) {
        CloseHandle(h);
        HeapFree(GetProcessHeap(), 0, wav_raw);
        return DIAG_WARN;
    }
    started = TRUE;

    step_in  = (APPLE_AUDIO_DIAG_DUPLEX_STEP_IN *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*step_in));
    step_out = (APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*step_out));
    mic_cap  = total_frames + 48000u;
    mic_buf  = (int16_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)mic_cap * sizeof(int16_t));

    if (step_in && step_out && mic_buf) {
        while (offset < total_frames) {
            uint32_t chunk = total_frames - offset;
            if (chunk > APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES) {
                chunk = APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES;
            }
            step_in->tx_frames = chunk;
            step_in->wait_ms   = (chunk * 1000u) / sr;
            if (step_in->wait_ms < 20u) {
                step_in->wait_ms = 20u;
            }
            if (step_in->wait_ms > APPLE_AUDIO_DIAG_DUPLEX_MAX_WAIT_MS) {
                step_in->wait_ms = APPLE_AUDIO_DIAG_DUPLEX_MAX_WAIT_MS;
            }
            memcpy(step_in->tx_pcm_stereo, pcm_stereo + ((size_t)offset * 2u), (size_t)chunk * 4u);

            bytes_ret = 0;
            memset(step_out, 0, sizeof(*step_out));
            if (!DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STEP,
                                 step_in, sizeof(*step_in),
                                 step_out, sizeof(*step_out), &bytes_ret, NULL) ||
                bytes_ret < sizeof(*step_out)) {
                diag_printf("[HWTEST-AUDIO] DUPLEX_STEP #%u failed (err=%lu)\n", step_idx, GetLastError());
                break;
            }

            if (step_out->peak_q31_woofer > max_woofer)   max_woofer = step_out->peak_q31_woofer;
            if (step_out->peak_q31_tweeter > max_tweeter) max_tweeter = step_out->peak_q31_tweeter;
            if (step_out->rx_peak_pcm16 > max_rx_peak)    max_rx_peak = step_out->rx_peak_pcm16;
            total_rx_nonzero += step_out->rx_nonzero;
            max_faults |= step_out->dsp_fault_flags;

            if (step_out->rx_frames_read > 0u) {
                uint32_t to_copy = step_out->rx_frames_read;
                if (to_copy > APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES) {
                    to_copy = APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES;
                }
                if (mic_frames + to_copy > mic_cap) {
                    to_copy = mic_cap - mic_frames;
                }
                if (to_copy > 0u) {
                    memcpy(mic_buf + mic_frames, step_out->rx_pcm_mono, (size_t)to_copy * sizeof(int16_t));
                    mic_frames += to_copy;
                }
            }

            offset += chunk;
            step_idx++;

            if ((step_idx % 30u) == 0u || offset >= total_frames) {
                diag_printf("[HWTEST-AUDIO] Progress step=%u tx=%u/%u rx=%u rx_peak=%ld woof=%ld twt=%ld faults=0x%08X\n",
                            step_idx, offset, total_frames, mic_frames,
                            (long)max_rx_peak, (long)max_woofer, (long)max_tweeter, max_faults);
            }

            if (step_out->status != 0 || step_out->dsp_fault_flags != 0u) {
                diag_printf("[HWTEST-AUDIO] Early stop at step=%u: status=%ld faults=0x%08X\n",
                            step_idx, (long)step_out->status, step_out->dsp_fault_flags);
                break;
            }
        }
    }

    if (started) {
        memset(&dstop_out, 0, sizeof(dstop_out));
        bytes_ret = 0;
        if (DeviceIoControl(h, IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STOP,
                            NULL, 0, &dstop_out, sizeof(dstop_out), &bytes_ret, NULL) &&
            bytes_ret >= sizeof(dstop_out)) {
            diag_printf("[HWTEST-AUDIO] DUPLEX_STOP: status=%ld muted_after=%u faults=0x%08X total_tx=%u total_rx=%u\n",
                        (long)dstop_out.status, dstop_out.hw_muted_after, dstop_out.dsp_fault_flags,
                        dstop_out.total_tx_frames, dstop_out.total_rx_frames);
            max_faults |= dstop_out.dsp_fault_flags;
        } else {
            diag_printf("[HWTEST-AUDIO] DUPLEX_STOP failed (err=%lu)\n", GetLastError());
        }
    }

    if (mic_buf && mic_frames > 0u) {
        int64_t sum = 0;
        uint64_t sq_sum = 0;
        uint32_t nz = 0;
        int32_t peak = 0;
        uint32_t j;
        size_t out_wav_len = 0;
        uint8_t *out_wav = build_mono_wav_buffer(mic_buf, mic_frames, sr, &out_wav_len);

        for (j = 0; j < mic_frames; ++j) {
            int32_t v = (int32_t)mic_buf[j];
            int32_t av = (v < 0) ? -v : v;
            if (av > peak) peak = av;
            if (v != 0) nz++;
            sum += v;
        }
        {
            int32_t dc = (int32_t)(sum / (int64_t)mic_frames);
            uint32_t rms;
            for (j = 0; j < mic_frames; ++j) {
                int64_t d = (int64_t)mic_buf[j] - (int64_t)dc;
                sq_sum += (uint64_t)(d * d);
            }
            rms = isqrt_u64(sq_sum / (uint64_t)mic_frames);
            diag_printf("[HWTEST-AUDIO] Recorded WAV: %u frames (%u.%us) peak=%ld rms=%u dc=%ld nonzero=%u/%u\n",
                        mic_frames, mic_frames / sr, ((mic_frames % sr) * 10u) / sr,
                        (long)peak, rms, (long)dc, nz, mic_frames);
        }

        if (out_wav && out_wav_len > 44u) {
            FILE *fp = fopen("X:\\asiwin_mic_rec.wav", "wb");
            if (fp) {
                fwrite(out_wav, 1, out_wav_len, fp);
                fclose(fp);
                diag_printf("[HWTEST-AUDIO] Saved X:\\asiwin_mic_rec.wav (%zu bytes)\n", out_wav_len);
            }
            if (exports && export_count && *export_count < ASW_MAX_EXPORT_FILES) {
                ASW_EXPORT_ITEM *it = &exports[(*export_count)++];
                it->file_id = 2u;
                strncpy(it->filename, "asiwin_mic_rec.wav", sizeof(it->filename) - 1u);
                it->data  = out_wav;
                it->size  = out_wav_len;
                it->owned = TRUE;
                out_wav = NULL;
            }
            if (out_wav) {
                HeapFree(GetProcessHeap(), 0, out_wav);
            }
        }
    }

    ok = (offset >= total_frames && max_faults == 0u && mic_frames > 0u && total_rx_nonzero > 0u);

    if (mic_buf)  HeapFree(GetProcessHeap(), 0, mic_buf);
    if (step_out) HeapFree(GetProcessHeap(), 0, step_out);
    if (step_in)  HeapFree(GetProcessHeap(), 0, step_in);
    CloseHandle(h);
    HeapFree(GetProcessHeap(), 0, wav_raw);
    return ok ? DIAG_PASS : DIAG_WARN;
}

static DIAG_RESULT hwtest_02_camera_photo_video(ASW_EXPORT_ITEM *exports, uint32_t *export_count)
{
    HANDLE h;
    APPCAM_CAPS caps;
    APPCAM_FW_DIAG fw;
    APPCAM_START_STREAM_REQ sreq;
    DWORD bytes_ret = 0;
    BOOL fw_ready = FALSE;
    uint32_t video_frames = 0;

    diag_printf("\n=== [HWTEST 2/4] CAMERA ISP: Live HW Probe, Photo & Short Video Capture ===\n");

    h = CreateFileW(L"\\\\.\\AppleCamera",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[HWTEST-CAM] Failed to open \\\\.\\AppleCamera (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&caps, 0, sizeof(caps));
    memset(&fw, 0, sizeof(fw));
    if (DeviceIoControl(h, IOCTL_APPCAM_GET_CAPS, NULL, 0, &caps, sizeof(caps), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(caps)) {
        caps.SocName[sizeof(caps.SocName) - 1] = '\0';
        caps.SensorDesc[sizeof(caps.SensorDesc) - 1] = '\0';
        diag_printf("[HWTEST-CAM] Caps: SoC=%s(0x%04X) Gen=H%u Sensor=\"%s\" Max=%ux%u@%u Flags=0x%08X\n",
                    caps.SocName, caps.ChipId, caps.FwGen, caps.SensorDesc,
                    caps.MaxWidth, caps.MaxHeight, caps.MaxFps, caps.Flags);
    }
    if (DeviceIoControl(h, IOCTL_APPCAM_GET_FW_DIAG, NULL, 0, &fw, sizeof(fw), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(fw)) {
        fw.StateName[sizeof(fw.StateName) - 1] = '\0';
        fw.BoardId[sizeof(fw.BoardId) - 1] = '\0';
        diag_printf("[HWTEST-CAM] FW: State=%u(%s) Present=%u Valid=%u ASC_VER=0x%08X COPROC_CTRL=0x%08X COPROC_STAT=0x%08X Err=%ld\n",
                    fw.FwState, fw.StateName[0] ? fw.StateName : "unknown",
                    fw.FwPresent, fw.FwValid, fw.FwCrc32,
                    fw.FwPayloadOffset, fw.FwPayloadSize, (long)fw.FwErrorCode);
        diag_printf("[HWTEST-CAM] Cal: Present=%u Valid=%u Size=%uB Board=%s Native=%ux%u@%u\n",
                    fw.CalPresent, fw.CalValid, fw.CalSizeBytes,
                    fw.BoardId[0] ? fw.BoardId : "-",
                    fw.SensorNativeWidth, fw.SensorNativeHeight, fw.SensorMaxFps);
    }

    fw_ready = (fw.FwPresent != 0u && fw.FwValid != 0u) ||
               ((caps.Flags & APPCAM_CAPS_FLAG_FW_READY) != 0u);
    if (!fw_ready) {
        diag_printf("[HWTEST-CAM] ISP coprocessor not booted (ASC_VER=0x%08X COPROC_CTRL=0x%08X); pixel photo/video skipped honestly -> WARN\n",
                    fw.FwCrc32, fw.FwPayloadOffset);
        CloseHandle(h);
        return DIAG_WARN;
    }

    memset(&sreq, 0, sizeof(sreq));
    sreq.StructSize   = sizeof(sreq);
    sreq.OutputFormat = APPLE_ISP_FMT_NV12;

    if (DeviceIoControl(h, IOCTL_APPCAM_START_STREAM, &sreq, sizeof(sreq), NULL, 0, &bytes_ret, NULL)) {
        const SIZE_T fbuf_sz = (SIZE_T)(8u * 1024u * 1024u);
        uint8_t *fbuf = (uint8_t *)VirtualAlloc(NULL, fbuf_sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        uint8_t *video_buf = NULL;
        size_t video_used = 0;
        size_t video_cap = 0;
        BOOL got_photo = FALSE;
        uint32_t attempt;

        if (fbuf) {
            for (attempt = 0; attempt < 30u && video_frames < 8u; ++attempt) {
                bytes_ret = 0;
                if (DeviceIoControl(h, IOCTL_APPCAM_READ_FRAME, NULL, 0,
                                    fbuf, (DWORD)fbuf_sz, &bytes_ret, NULL) &&
                    bytes_ret > sizeof(APPCAM_FRAME_HEADER)) {
                    const APPCAM_FRAME_HEADER *hdr = (const APPCAM_FRAME_HEADER *)fbuf;
                    const uint8_t *pay = fbuf + sizeof(APPCAM_FRAME_HEADER);
                    size_t avail = bytes_ret - sizeof(APPCAM_FRAME_HEADER);
                    size_t plen = (hdr->PayloadBytes <= avail) ? (size_t)hdr->PayloadBytes : avail;

                    if (!got_photo && plen > 0u) {
                        FILE *fp = fopen("X:\\asiwin_photo.nv12", "wb");
                        if (fp) {
                            fwrite(pay, 1, plen, fp);
                            fclose(fp);
                        }
                        if (exports && export_count && *export_count < ASW_MAX_EXPORT_FILES) {
                            uint8_t *copy = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, plen);
                            if (copy) {
                                ASW_EXPORT_ITEM *it = &exports[(*export_count)++];
                                memcpy(copy, pay, plen);
                                it->file_id = 3u;
                                strncpy(it->filename, "asiwin_photo.nv12", sizeof(it->filename) - 1u);
                                it->data  = copy;
                                it->size  = plen;
                                it->owned = TRUE;
                            }
                        }
                        diag_printf("[HWTEST-CAM] Photo captured: %ux%u %s (%zu bytes)\n",
                                    hdr->Width, hdr->Height, isp_fmt_name(hdr->OutputFormat), plen);
                        got_photo = TRUE;
                        video_cap = plen * 8u;
                        if (video_cap <= 28u * 1024u * 1024u) {
                            video_buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, video_cap);
                        }
                    }

                    if (video_buf && video_used + plen <= video_cap) {
                        memcpy(video_buf + video_used, pay, plen);
                        video_used += plen;
                        video_frames++;
                    }
                }
                Sleep(70);
            }
            VirtualFree(fbuf, 0, MEM_RELEASE);
        }

        if (video_buf && video_used > 0u) {
            FILE *fp = fopen("X:\\asiwin_video.nv12", "wb");
            if (fp) {
                fwrite(video_buf, 1, video_used, fp);
                fclose(fp);
            }
            if (exports && export_count && *export_count < ASW_MAX_EXPORT_FILES) {
                ASW_EXPORT_ITEM *it = &exports[(*export_count)++];
                it->file_id = 4u;
                strncpy(it->filename, "asiwin_video.nv12", sizeof(it->filename) - 1u);
                it->data  = video_buf;
                it->size  = video_used;
                it->owned = TRUE;
                video_buf = NULL;
            }
            diag_printf("[HWTEST-CAM] Video captured: %u frames (%zu bytes)\n", video_frames, video_used);
        }
        if (video_buf) {
            HeapFree(GetProcessHeap(), 0, video_buf);
        }
        (void)DeviceIoControl(h, IOCTL_APPCAM_STOP_STREAM, NULL, 0, NULL, 0, &bytes_ret, NULL);
    } else {
        diag_printf("[HWTEST-CAM] START_STREAM failed (err=%lu)\n", GetLastError());
    }

    CloseHandle(h);
    return (video_frames > 0u) ? DIAG_PASS : DIAG_WARN;
}

static DIAG_RESULT hwtest_03_wifi_scan_and_connect(void)
{
    HANDLE h;
    APPLE_WLAN_DIAG_STATUS_OUT st;
    APPLE_WLAN_DIAG_SCAN_OUT *scan = NULL;
    APPLE_WLAN_DIAG_CONNECT_IN cin;
    APPLE_WLAN_DIAG_CONNECT_OUT cout;
    DWORD bytes_ret = 0;
    BOOL connected = FALSE;
    uint32_t i;

    diag_printf("\n=== [HWTEST 3/4] WIFI 6: BCM4387 Live Scan & Connect to \"%s\" ===\n", g_opt_wifi_ssid);

    h = CreateFileW(L"\\\\.\\AppleWlanDiag",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[HWTEST-WIFI] Failed to open \\\\.\\AppleWlanDiag (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&st, 0, sizeof(st));
    if (DeviceIoControl(h, IOCTL_APPLE_WLAN_DIAG_STATUS, NULL, 0, &st, sizeof(st), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(st)) {
        diag_printf("[HWTEST-WIFI] Status: PCI=%04X:%04X Chip=BCM%04X fw=%u nvram=%u clm=%u txcap=%u msgbuf=%u radio=%u MAC=%02X:%02X:%02X:%02X:%02X:%02X err=0x%08lX\n",
                    st.vendor_id, st.device_id, st.chip_id,
                    (unsigned)st.fw_loaded, (unsigned)st.nvram_loaded,
                    (unsigned)st.clm_loaded, (unsigned)st.txcap_loaded,
                    (unsigned)st.msgbuf_ready, (unsigned)st.radio_up,
                    st.mac_addr[0], st.mac_addr[1], st.mac_addr[2],
                    st.mac_addr[3], st.mac_addr[4], st.mac_addr[5],
                    (unsigned long)st.last_error);
    }

    scan = (APPLE_WLAN_DIAG_SCAN_OUT *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*scan));
    if (scan) {
        bytes_ret = 0;
        if (DeviceIoControl(h, IOCTL_APPLE_WLAN_DIAG_SCAN, NULL, 0, scan, (DWORD)sizeof(*scan), &bytes_ret, NULL) &&
            bytes_ret >= 8u) {
            uint32_t cnt = (scan->bss_count > APPLE_WLAN_DIAG_MAX_BSSS) ? APPLE_WLAN_DIAG_MAX_BSSS : scan->bss_count;
            diag_printf("[HWTEST-WIFI] Scan: bss_count=%u status=0x%08lX\n", cnt, (unsigned long)scan->status);
            for (i = 0; i < cnt; ++i) {
                const APPLE_WLAN_DIAG_BSS_ENTRY *b = &scan->bss[i];
                char sname[36];
                size_t slen = (b->ssid_len > 32u) ? 32u : b->ssid_len;
                size_t j;
                for (j = 0; j < slen; ++j) {
                    unsigned char c = b->ssid[j];
                    sname[j] = (c >= 0x20u && c < 0x7Fu) ? (char)c : '?';
                }
                sname[slen] = '\0';
                diag_printf("[HWTEST-WIFI]   [%02u] %02X:%02X:%02X:%02X:%02X:%02X Ch=%3u RSSI=%4d dBm %-8s \"%s\"\n",
                            i, b->bssid[0], b->bssid[1], b->bssid[2],
                            b->bssid[3], b->bssid[4], b->bssid[5],
                            (unsigned)b->channel, (int)b->rssi,
                            wlan_sec_str(b->security_flags), sname[0] ? sname : "<hidden>");
            }
        } else {
            diag_printf("[HWTEST-WIFI] SCAN IOCTL failed (err=%lu)\n", GetLastError());
        }
        HeapFree(GetProcessHeap(), 0, scan);
    }

    memset(&cin, 0, sizeof(cin));
    memset(&cout, 0, sizeof(cout));
    {
        size_t sl = strlen(g_opt_wifi_ssid);
        if (sl > 32u) sl = 32u;
        cin.ssid_len   = (uint32_t)sl;
        memcpy(cin.ssid, g_opt_wifi_ssid, sl);
        cin.auth_open  = 1u;
        cin.timeout_ms = 8000u;
    }

    bytes_ret = 0;
    diag_printf("[HWTEST-WIFI] Attempting open association to SSID=\"%s\" (timeout=%u ms)...\n",
                g_opt_wifi_ssid, cin.timeout_ms);
    if (DeviceIoControl(h, IOCTL_APPLE_WLAN_DIAG_CONNECT,
                        &cin, sizeof(cin), &cout, sizeof(cout), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(cout)) {
        connected = (cout.connected != 0u);
        diag_printf("[HWTEST-WIFI] Connect result: status=0x%08lX connected=%u BSSID=%02X:%02X:%02X:%02X:%02X:%02X ch=%u rssi=%d dBm assoc_status=%u events=%u\n",
                    (unsigned long)cout.status, (unsigned)cout.connected,
                    cout.bssid[0], cout.bssid[1], cout.bssid[2],
                    cout.bssid[3], cout.bssid[4], cout.bssid[5],
                    (unsigned)cout.channel, (int)cout.rssi_dbm,
                    cout.assoc_status, cout.events_seen);
    } else {
        diag_printf("[HWTEST-WIFI] CONNECT IOCTL failed (err=%lu bytes=%lu)\n",
                    GetLastError(), (unsigned long)bytes_ret);
    }

    CloseHandle(h);
    return (st.fw_loaded && connected) ? DIAG_PASS : DIAG_WARN;
}

static DIAG_RESULT hwtest_04_bt_scan(void)
{
    HANDLE h;
    APPLE_BT_DIAG_STATUS_OUT st;
    APPLE_BT_DIAG_SCAN_IN sin;
    APPLE_BT_DIAG_SCAN_OUT *sout = NULL;
    DWORD bytes_ret = 0;
    BOOL scan_ok = FALSE;
    uint32_t i;

    diag_printf("\n=== [HWTEST 4/4] BLUETOOTH: BCM4387 Status & Live BLE + Classic Scan ===\n");

    h = CreateFileW(L"\\\\.\\AppleBtDiag",
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        diag_printf("[HWTEST-BT] Failed to open \\\\.\\AppleBtDiag (err=%lu)\n", GetLastError());
        return DIAG_FAIL;
    }

    memset(&st, 0, sizeof(st));
    if (DeviceIoControl(h, IOCTL_APPLE_BT_DIAG_STATUS, NULL, 0, &st, sizeof(st), &bytes_ret, NULL) &&
        bytes_ret >= sizeof(st)) {
        diag_printf("[HWTEST-BT] Status: PCI=%04X:%04X fw_staged=%u patchram=%u hci_reset=%u HCI_Ver=0x%02X LMP=0x%04X BD_ADDR=%02X:%02X:%02X:%02X:%02X:%02X err=0x%08lX\n",
                    st.vendor_id, st.device_id,
                    (unsigned)st.fw_staged, (unsigned)st.patchram_done,
                    (unsigned)st.hci_reset_ok, (unsigned)st.hci_version,
                    (unsigned)st.lmp_subversion,
                    st.bd_addr[5], st.bd_addr[4], st.bd_addr[3],
                    st.bd_addr[2], st.bd_addr[1], st.bd_addr[0],
                    (unsigned long)st.last_error);
    }

    sout = (APPLE_BT_DIAG_SCAN_OUT *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*sout));
    if (sout) {
        sin.timeout_ms = 5000u;
        sin.scan_mode  = 0u; /* BLE + Classic */
        bytes_ret = 0;
        diag_printf("[HWTEST-BT] Scanning BLE + Classic devices (%u ms)...\n", sin.timeout_ms);
        if (DeviceIoControl(h, IOCTL_APPLE_BT_DIAG_SCAN,
                            &sin, sizeof(sin), sout, (DWORD)sizeof(*sout), &bytes_ret, NULL) &&
            bytes_ret >= 8u) {
            uint32_t cnt = (sout->device_count > APPLE_BT_DIAG_MAX_DEVICES)
                           ? APPLE_BT_DIAG_MAX_DEVICES : sout->device_count;
            scan_ok = (sout->status == 0 && cnt > 0u);
            diag_printf("[HWTEST-BT] Scan complete: status=0x%08lX device_count=%u\n",
                        (unsigned long)sout->status, cnt);
            for (i = 0; i < cnt; ++i) {
                const APPLE_BT_DIAG_DEVICE *d = &sout->devices[i];
                char dname[36];
                size_t nlen = (d->name_len > 32u) ? 32u : d->name_len;
                size_t j;
                for (j = 0; j < nlen; ++j) {
                    unsigned char c = d->name[j];
                    dname[j] = (c >= 0x20u && c < 0x7Fu) ? (char)c : '?';
                }
                dname[nlen] = '\0';
                diag_printf("[HWTEST-BT]   [%02u] %02X:%02X:%02X:%02X:%02X:%02X %-3s RSSI=%4d dBm Name=\"%s\"\n",
                            i, d->bd_addr[5], d->bd_addr[4], d->bd_addr[3],
                            d->bd_addr[2], d->bd_addr[1], d->bd_addr[0],
                            d->is_le ? "BLE" : "BR", (int)d->rssi,
                            dname[0] ? dname : "<unnamed>");
            }
        } else {
            diag_printf("[HWTEST-BT] SCAN IOCTL failed (err=%lu)\n", GetLastError());
        }
        HeapFree(GetProcessHeap(), 0, sout);
    }

    CloseHandle(h);
    return (st.patchram_done && st.hci_reset_ok && scan_ok) ? DIAG_PASS : DIAG_WARN;
}

static int run_hw_media_test_mode(void)
{
    ASW_EXPORT_ITEM exports[ASW_MAX_EXPORT_FILES];
    uint32_t export_count = 0;
    DIAG_RESULT r_aud, r_cam, r_wifi, r_bt;
    uint32_t pass_cnt = 0, warn_cnt = 0, fail_cnt = 0;
    DIAG_RESULT results[4];
    uint32_t i;
    void *ram_bundle = NULL;
    uint32_t ram_pages = 0;
    size_t ram_bytes = 0;
    SYSTEMTIME st;

    memset(exports, 0, sizeof(exports));
    diag_open_sinks("X:\\asiwin_hwtest.log");
    GetSystemTime(&st);

    diag_printf("========================================================================\n");
    diag_printf(" AsiWin Wave22 End-to-End Media & Radio Hardware Test (ARM64 WinPE)\n");
    diag_printf(" UTC: %04u-%02u-%02u %02u:%02u:%02u | WAV=%s | Vol=%u%% | WiFi=%s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                g_opt_wav_path, (unsigned)g_opt_vol_pct, g_opt_wifi_ssid);
    diag_printf("========================================================================\n");

    r_aud  = hwtest_01_audio_music_and_mic(exports, &export_count);
    r_cam  = hwtest_02_camera_photo_video(exports, &export_count);
    r_wifi = hwtest_03_wifi_scan_and_connect();
    r_bt   = hwtest_04_bt_scan();

    results[0] = r_aud;
    results[1] = r_cam;
    results[2] = r_wifi;
    results[3] = r_bt;
    for (i = 0; i < 4u; ++i) {
        if (results[i] == DIAG_PASS) pass_cnt++;
        else if (results[i] == DIAG_WARN) warn_cnt++;
        else fail_cnt++;
    }

    diag_printf("\n========================================================================\n");
    diag_printf("[ASIWIN-HWTEST-SUMMARY] AUDIO_DUPLEX=%s CAMERA=%s WIFI=%s BT=%s | PASS=%u WARN=%u FAIL=%u\n",
                result_str(r_aud), result_str(r_cam), result_str(r_wifi), result_str(r_bt),
                pass_cnt, warn_cnt, fail_cnt);
    diag_printf("========================================================================\n");

    /* Close log file so we can read it back cleanly into the RAM export bundle */
    if (g_log_file) {
        fflush(g_log_file);
        fclose(g_log_file);
        g_log_file = NULL;
    }

    /* Include asiwin_hwtest.log (file_id=1) and optional asiwin_diag.log (file_id=5) */
    {
        size_t lsz = 0;
        uint8_t *lbuf = read_entire_file(g_log_path_used, &lsz);
        if (lbuf && lsz > 0u && export_count < ASW_MAX_EXPORT_FILES) {
            ASW_EXPORT_ITEM *it = &exports[export_count++];
            it->file_id = 1u;
            strncpy(it->filename, "asiwin_hwtest.log", sizeof(it->filename) - 1u);
            it->data  = lbuf;
            it->size  = lsz;
            it->owned = TRUE;
        }
    }
    {
        size_t dsz = 0;
        uint8_t *dbuf = read_entire_file("X:\\asiwin_diag.log", &dsz);
        if (dbuf && dsz > 0u && export_count < ASW_MAX_EXPORT_FILES) {
            ASW_EXPORT_ITEM *it = &exports[export_count++];
            it->file_id = 5u;
            strncpy(it->filename, "asiwin_diag.log", sizeof(it->filename) - 1u);
            it->data  = dbuf;
            it->size  = dsz;
            it->owned = TRUE;
        }
    }

    ram_bundle = pack_ram_export_bundle(exports, export_count, &ram_pages, &ram_bytes);
    if (ram_bundle) {
        printf("\n[ASIWIN-HWTEST] RAM EXPORT READY: %u files, %u data pages (%.2f MiB) tag=0x%08X\n",
               export_count, ram_pages, (double)ram_bytes / (1024.0 * 1024.0), ASW_SESSION_TAG);
        fflush(stdout);
        if (g_opt_hold_ram) {
            printf("[ASIWIN-HWTEST] Keeping artifacts pinned in RAM for host extraction.\n");
            printf("[ASIWIN-HWTEST] Tell the host 'Done' now. Press ENTER ONLY after host extraction completes...\n");
            fflush(stdout);
            (void)getchar();
        }
        VirtualFree(ram_bundle, 0, MEM_RELEASE);
    }

    for (i = 0; i < export_count; ++i) {
        if (exports[i].owned && exports[i].data) {
            HeapFree(GetProcessHeap(), 0, exports[i].data);
        }
    }
    diag_close_sinks();
    return (fail_cnt == 0u) ? 0 : 1;
}

/* ==========================================================================
 * Standalone --gpu-wddm Mode: WDDM 3D, Vulkan ICD, AppleMedia, AppleAne,
 *                             Modern Standby (powercfg /a) & Live CPU Clock
 * ========================================================================== */

static void diag_run_powercfg_a(void)
{
    SECURITY_ATTRIBUTES sa;
    HANDLE h_read = NULL, h_write = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t cmd[] = L"powercfg.exe /a";
    char buf[4096];
    size_t total = 0u;
    DWORD avail = 0u;

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) {
        return;
    }
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = h_write;
    si.hStdError  = h_write;

    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        diag_printf("[WDDM-SLEEP] powercfg.exe /a unavailable (err=%lu; expected in WinPE)\n",
                    (unsigned long)GetLastError());
        CloseHandle(h_read);
        CloseHandle(h_write);
        return;
    }
    CloseHandle(h_write);
    h_write = NULL;

    (void)WaitForSingleObject(pi.hProcess, 3000u);
    while (total + 1u < sizeof(buf) && PeekNamedPipe(h_read, NULL, 0, NULL, &avail, NULL) && avail > 0u) {
        DWORD got = 0u;
        DWORD want = (DWORD)(sizeof(buf) - 1u - total);
        if (want > avail) want = avail;
        if (!ReadFile(h_read, buf + total, want, &got, NULL) || got == 0u) {
            break;
        }
        total += got;
    }
    buf[total] = '\0';

    CloseHandle(h_read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (total > 0u) {
        char *p = buf;
        while (*p != '\0') {
            char *eol = p;
            while (*eol != '\0' && *eol != '\r' && *eol != '\n') {
                eol++;
            }
            if (eol > p) {
                char saved = *eol;
                *eol = '\0';
                while (*p == ' ' || *p == '\t') p++;
                if (*p != '\0') {
                    diag_printf("[POWERCFG] %s\n", p);
                }
                *eol = saved;
            }
            p = eol;
            while (*p == '\r' || *p == '\n') p++;
        }
    }
}

static DIAG_RESULT diag_wddm_check_media_and_ane(void)
{
    HDEVINFO hdev;
    SP_DEVINFO_DATA did;
    DWORD idx;
    uint32_t media_pnp = 0u;
    uint32_t media_ok = 0u;
    uint32_t ane_pnp = 0u;
    uint32_t ane_ok = 0u;
    HANDLE h_med;
    HANDLE h_ane;
    HKEY hk_mft = NULL;

    diag_printf("\n=== [WDDM 4/5] MEDIA_ANE: AppleMedia (AVD/AVE/AJP) & AppleAne (NPU) ===\n");

    hdev = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hdev != INVALID_HANDLE_VALUE) {
        memset(&did, 0, sizeof(did));
        did.cbSize = sizeof(did);
        for (idx = 0u; SetupDiEnumDeviceInfo(hdev, idx, &did); ++idx) {
            wchar_t inst_w[256], desc_w[256], svc_w[128];
            char inst_u[256], desc_u[256], svc_u[128];
            ULONG st = 0u, prob = 0u;
            CONFIGRET cr;
            BOOL is_media, is_ane;

            if (!SetupDiGetDeviceInstanceIdW(hdev, &did, inst_w, 256u, NULL)) {
                continue;
            }
            wide_to_utf8(inst_w, inst_u, sizeof(inst_u));
            is_media = str_icontains(inst_u, "APM0") || str_icontains(inst_u, "APPL000E");
            is_ane   = str_icontains(inst_u, "APN0") || str_icontains(inst_u, "APPL000F") ||
                       str_icontains(inst_u, "APPL8900") || str_icontains(inst_u, "APPLEANE") ||
                       str_icontains(inst_u, "AURA8145") || str_icontains(inst_u, "AURA6035");
            if (!is_media && !is_ane) {
                continue;
            }
            desc_w[0] = L'\0';
            svc_w[0]  = L'\0';
            (void)SetupDiGetDeviceRegistryPropertyW(hdev, &did, SPDRP_DEVICEDESC, NULL,
                                                    (PBYTE)desc_w, sizeof(desc_w) - sizeof(wchar_t), NULL);
            (void)SetupDiGetDeviceRegistryPropertyW(hdev, &did, SPDRP_SERVICE, NULL,
                                                    (PBYTE)svc_w, sizeof(svc_w) - sizeof(wchar_t), NULL);
            wide_to_utf8(desc_w, desc_u, sizeof(desc_u));
            wide_to_utf8(svc_w, svc_u, sizeof(svc_u));
            cr = CM_Get_DevNode_Status(&st, &prob, did.DevInst, 0);
            if (is_media) {
                media_pnp++;
                if (cr == CR_SUCCESS && prob == 0u) media_ok++;
                diag_printf("[MEDIA] PnP: %s | Desc=\"%s\" Svc=%s Problem=%lu(%s)\n",
                            inst_u, desc_u[0] ? desc_u : "-", svc_u[0] ? svc_u : "-",
                            (unsigned long)prob, (cr == CR_SUCCESS) ? cm_problem_name(prob) : "CM_ERR");
            } else {
                ane_pnp++;
                if (cr == CR_SUCCESS && prob == 0u) ane_ok++;
                diag_printf("[ANE]   PnP: %s | Desc=\"%s\" Svc=%s Problem=%lu(%s)\n",
                            inst_u, desc_u[0] ? desc_u : "-", svc_u[0] ? svc_u : "-",
                            (unsigned long)prob, (cr == CR_SUCCESS) ? cm_problem_name(prob) : "CM_ERR");
            }
        }
        SetupDiDestroyDeviceInfoList(hdev);
    }

    h_med = CreateFileW(L"\\\\.\\AppleMedia", GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    if (h_med != INVALID_HANDLE_VALUE) {
        DIAG_APPLE_MEDIA_QUERY_CAPS caps;
        DWORD br = 0u;
        memset(&caps, 0, sizeof(caps));
        caps.hdr.magic       = DIAG_APPLE_MEDIA_IOCTL_MAGIC;
        caps.hdr.abi_version = DIAG_APPLE_MEDIA_ABI_VERSION;
        caps.hdr.struct_size = (uint32_t)sizeof(caps);
        if (DeviceIoControl(h_med, IOCTL_APPLE_MEDIA_QUERY_CAPS,
                            &caps, (DWORD)sizeof(caps),
                            &caps, (DWORD)sizeof(caps), &br, NULL) &&
            br >= sizeof(caps) && caps.hdr.status == 0) {
            media_ok++;
            diag_printf("[MEDIA] \\\\.\\AppleMedia Caps: SoC=0x%04X avd_ver=%u caps=0x%016llX (H264=%u HEVC=%u VP9=%u AV1=%u Enc=%u ProRes=%u)\n",
                        caps.soc_id, caps.avd_version, (unsigned long long)caps.cap_flags,
                        (caps.cap_flags & DIAG_APPLE_MEDIA_CAP_AVD_H264_DEC) ? 1u : 0u,
                        (caps.cap_flags & DIAG_APPLE_MEDIA_CAP_AVD_HEVC_DEC) ? 1u : 0u,
                        (caps.cap_flags & DIAG_APPLE_MEDIA_CAP_AVD_VP9_DEC) ? 1u : 0u,
                        (caps.cap_flags & DIAG_APPLE_MEDIA_CAP_AVD_AV1_DEC) ? 1u : 0u,
                        (caps.cap_flags & DIAG_APPLE_MEDIA_CAP_AVE_H264_ENC) ? 1u : 0u,
                        (caps.cap_flags & DIAG_APPLE_MEDIA_CAP_APR_PRORES) ? 1u : 0u);
            diag_printf("[MEDIA] Limits: MaxDec=%ux%u MaxEnc=%ux%u Engines(AVD=%u AVE=%u AJP=%u APR=%u) HwReady=0x%X\n",
                        caps.max_decode_width, caps.max_decode_height,
                        caps.max_encode_width, caps.max_encode_height,
                        caps.avd_engine_count, caps.ave_engine_count,
                        caps.ajp_engine_count, caps.apr_engine_count,
                        caps.hw_ready_mask);
        } else {
            diag_printf("[MEDIA] \\\\.\\AppleMedia opened but QUERY_CAPS failed (err=%lu status=%ld)\n",
                        (unsigned long)GetLastError(), (long)caps.hdr.status);
        }
        CloseHandle(h_med);
    } else {
        diag_printf("[MEDIA] \\\\.\\AppleMedia absent (err=%lu; expected until ACPI APM08132/APM08112/APPL000E enabled via --flags +0x400000)\n",
                    (unsigned long)GetLastError());
    }

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Classes\\CLSID\\{A4E1D211-6B47-4E91-9C2F-8112414D4544}\\InprocServer32",
                      0, KEY_READ, &hk_mft) == ERROR_SUCCESS && hk_mft != NULL) {
        wchar_t dll_w[260];
        DWORD sz = sizeof(dll_w) - sizeof(wchar_t);
        char dll_u[260];
        memset(dll_w, 0, sizeof(dll_w));
        if (RegQueryValueExW(hk_mft, NULL, NULL, NULL, (LPBYTE)dll_w, &sz) == ERROR_SUCCESS) {
            wide_to_utf8(dll_w, dll_u, sizeof(dll_u));
            diag_printf("[MEDIA] AppleMediaMft COM Decoder CLSID registered: %s\n", dll_u);
        }
        RegCloseKey(hk_mft);
    } else {
        diag_printf("[MEDIA] AppleMediaMft COM Decoder CLSID not registered (run regsvr32 AppleMediaMft.dll)\n");
    }

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Classes\\CLSID\\{A4E1D212-6B47-4E91-9C2F-8112414D4544}\\InprocServer32",
                      0, KEY_READ, &hk_mft) == ERROR_SUCCESS && hk_mft != NULL) {
        diag_printf("[MEDIA] AppleMediaMft COM Encoder CLSID registered\n");
        RegCloseKey(hk_mft);
    } else {
        diag_printf("[MEDIA] AppleMediaMft COM Encoder CLSID not registered\n");
    }

    h_ane = CreateFileW(L"\\\\.\\AppleAne", GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    if (h_ane != INVALID_HANDLE_VALUE) {
        DIAG_APPLE_ANE_GET_CAPS acaps;
        DWORD br = 0u;
        memset(&acaps, 0, sizeof(acaps));
        acaps.hdr.magic       = DIAG_APPLE_ANE_IOCTL_MAGIC;
        acaps.hdr.abi_version = DIAG_APPLE_ANE_ABI_VERSION;
        acaps.hdr.struct_size = (uint32_t)sizeof(acaps);
        ane_ok++;
        if (DeviceIoControl(h_ane, IOCTL_APPLE_ANE_GET_CAPS,
                            &acaps, (DWORD)sizeof(acaps),
                            &acaps, (DWORD)sizeof(acaps), &br, NULL) &&
            br >= sizeof(acaps) && acaps.hdr.status == 0) {
            diag_printf("[ANE]   \\\\.\\AppleAne Caps: SoC=0x%04X gen=H%u type=0x%X cores=%u peak=%.1f TOPS state=%u caps=0x%016llX sram=%u KiB spi=%u bars=0x%X\n",
                        acaps.soc_id, acaps.ane_gen, acaps.ane_type, acaps.core_count,
                        (double)acaps.peak_tops_x10 / 10.0, acaps.hw_state,
                        (unsigned long long)acaps.cap_flags,
                        acaps.sram_size_kib, acaps.remapped_spi, acaps.bars_mapped_mask);
        } else {
            diag_printf("[ANE]   \\\\.\\AppleAne OPEN (GET_CAPS err=%lu status=%ld)\n",
                        (unsigned long)GetLastError(), (long)acaps.hdr.status);
        }
        CloseHandle(h_ane);
    } else {
        diag_printf("[ANE]   \\\\.\\AppleAne absent (err=%lu; install AppleAne.inf for ACPI\\APN08112 / APPL000F / APPL8900)\n",
                    (unsigned long)GetLastError());
    }

    diag_printf("[MEDIA_ANE] Summary: AppleMedia(pnp=%u ok=%u) AppleAne(pnp=%u ok=%u)\n",
                media_pnp, media_ok, ane_pnp, ane_ok);
    return (media_ok > 0u || ane_ok > 0u) ? DIAG_PASS : DIAG_WARN;
}

static int run_gpu_wddm_mode(void)
{
    DIAG_GPU_PROBE_SUMMARY gpu_sum;
    uint32_t active_displays = 0u;
    BOOL valid_mode = FALSE;
    DIAG_RESULT r_disp, r_dxgi, r_vk, r_med, r_pwr;
    uint32_t pass_cnt = 0u, warn_cnt = 0u, fail_cnt = 0u;
    DIAG_RESULT res[5];
    uint32_t i;
    SYSTEMTIME st;

    memset(&gpu_sum, 0, sizeof(gpu_sum));
    diag_open_sinks("X:\\asiwin_diag.log");
    GetSystemTime(&st);

    diag_printf("========================================================================\n");
    diag_printf(" AsiWin Native ARM64 WDDM 3D / Vulkan / Media / ANE / Sleep & DVFS Audit\n");
    diag_printf(" UTC: %04u-%02u-%02u %02u:%02u:%02u | COM1=%s | Log=%s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                (g_com1_handle != INVALID_HANDLE_VALUE) ? "OPEN(115200 8N1)" : "ABSENT",
                g_log_file ? "OPEN" : "NONE");
    diag_printf("========================================================================\n");

    diag_printf("\n=== [WDDM 1/5] DISPLAY_GPU_PNP: APG28112 (AppleAgxWddm) vs APG08112 (AppleAgx) ===\n");
    diag_probe_display_pnp("WDDM-PNP", &active_displays, &valid_mode, &gpu_sum);
    r_disp = (gpu_sum.display_pnp_ok > 0u) ? DIAG_PASS : DIAG_FAIL;
    diag_printf("[WDDM 1/5] DISPLAY_GPU_PNP => %s (WDDM3D=%u KMDOD=%u)\n",
                result_str(r_disp), gpu_sum.has_apg2_wddm ? 1u : 0u, gpu_sum.has_apg0_kmdod ? 1u : 0u);

    diag_printf("\n=== [WDDM 2/5] DXGI_D3D11: Hardware Adapter vs WARP ===\n");
    diag_probe_dxgi_and_d3d11("WDDM-3D", &gpu_sum);
    r_dxgi = (gpu_sum.dxgi_hw_adapters > 0u || gpu_sum.d3d11_hw_ok) ? DIAG_PASS :
             (gpu_sum.dxgi_sw_adapters > 0u || gpu_sum.d3d11_warp_ok ? DIAG_WARN : DIAG_FAIL);
    diag_printf("[WDDM 2/5] DXGI_D3D11 => %s (hw_adapters=%u sw_adapters=%u d3d11_hw=%u)\n",
                result_str(r_dxgi), gpu_sum.dxgi_hw_adapters, gpu_sum.dxgi_sw_adapters,
                gpu_sum.d3d11_hw_ok ? 1u : 0u);

    diag_printf("\n=== [WDDM 3/5] VULKAN_ICD: Khronos Registry & asahi_d3dkmt_icd.json ===\n");
    diag_probe_vulkan_icds("WDDM-VK", &gpu_sum);
    r_vk = (gpu_sum.vk_asahi_d3dkmt_reg && gpu_sum.vk_asahi_d3dkmt_file) ? DIAG_PASS : DIAG_WARN;
    diag_printf("[WDDM 3/5] VULKAN_ICD => %s (asahi_d3dkmt=%u file=%u apple_agx=%u total_enabled=%u)\n",
                result_str(r_vk),
                gpu_sum.vk_asahi_d3dkmt_reg ? 1u : 0u,
                gpu_sum.vk_asahi_d3dkmt_file ? 1u : 0u,
                gpu_sum.vk_apple_agx_reg ? 1u : 0u,
                gpu_sum.vk_enabled_count);

    r_med = diag_wddm_check_media_and_ane();
    diag_printf("[WDDM 4/5] MEDIA_ANE => %s\n", result_str(r_med));

    diag_printf("\n=== [WDDM 5/5] SLEEP_DVFS: Modern Standby (powercfg /a), ApplePower Sleep & CPU Clock ===\n");
    {
        BOOL prev_no_bl = g_opt_no_bl;
        g_opt_no_bl = TRUE;
        r_pwr = check_04_power_bl_pd();
        g_opt_no_bl = prev_no_bl;
    }
    diag_run_powercfg_a();
    diag_printf("[WDDM 5/5] SLEEP_DVFS => %s\n", result_str(r_pwr));

    res[0] = r_disp;
    res[1] = r_dxgi;
    res[2] = r_vk;
    res[3] = r_med;
    res[4] = r_pwr;
    for (i = 0u; i < 5u; ++i) {
        if (res[i] == DIAG_PASS) pass_cnt++;
        else if (res[i] == DIAG_WARN) warn_cnt++;
        else fail_cnt++;
    }

    diag_printf("\n========================================================================\n");
    diag_printf("[ASIWIN-WDDM-SUMMARY] PASS=%u WARN=%u FAIL=%u\n", pass_cnt, warn_cnt, fail_cnt);
    diag_printf("========================================================================\n");

    diag_close_sinks();
    return (fail_cnt == 0u) ? 0 : 1;
}

static void print_usage(void)
{
    printf("Usage: asiwin_diag.exe [--all] [--only <1..11|NAME>] [--no-tone] [--no-backlight-pulse]\n");
    printf("       asiwin_diag.exe --gpu-wddm\n");
    printf("       asiwin_diag.exe --hw-media-test [--wav <path>] [--volume <0..100>] [--wifi-ssid <ssid>] [--hold-ram]\n");
}

int main(int argc, char **argv)
{
    const char *only_filter = NULL;
    int i;
    size_t k;
    uint32_t pass_cnt = 0;
    uint32_t warn_cnt = 0;
    uint32_t fail_cnt = 0;
    SYSTEMTIME st;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--all") == 0) {
            only_filter = NULL;
        } else if (strcmp(argv[i], "--no-tone") == 0) {
            g_opt_no_tone = TRUE;
        } else if (strcmp(argv[i], "--no-backlight-pulse") == 0) {
            g_opt_no_bl = TRUE;
        } else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
            only_filter = argv[++i];
        } else if (strcmp(argv[i], "--hw-media-test") == 0) {
            g_opt_hw_media = TRUE;
        } else if (strcmp(argv[i], "--gpu-wddm") == 0) {
            g_opt_gpu_wddm = TRUE;
        } else if (strcmp(argv[i], "--hold-ram") == 0) {
            g_opt_hold_ram = TRUE;
        } else if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) {
            g_opt_wav_path = argv[++i];
        } else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc) {
            g_opt_vol_pct = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--wifi-ssid") == 0 && i + 1 < argc) {
            g_opt_wifi_ssid = argv[++i];
        }
    }

    if (g_opt_hw_media) {
        return run_hw_media_test_mode();
    }
    if (g_opt_gpu_wddm) {
        return run_gpu_wddm_mode();
    }

    diag_open_sinks("X:\\asiwin_diag.log");
    GetSystemTime(&st);

    diag_printf("========================================================================\n");
    diag_printf(" AsiWin Native ARM64 WinPE Automated Hardware Verification Suite\n");
    diag_printf(" UTC: %04u-%02u-%02u %02u:%02u:%02u | COM1=%s | Log=%s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                (g_com1_handle != INVALID_HANDLE_VALUE) ? "OPEN(115200 8N1)" : "ABSENT",
                g_log_file ? "OPEN" : "NONE");
    diag_printf("========================================================================\n");

    for (k = 0; k < sizeof(g_checks) / sizeof(g_checks[0]); ++k) {
        DIAG_RESULT r;
        if (only_filter) {
            char num_str[16];
            sprintf(num_str, "%u", g_checks[k].id);
            if (!str_icontains(g_checks[k].name, only_filter) &&
                strcmp(num_str, only_filter) != 0) {
                continue;
            }
        }

        r = g_checks[k].fn();
        diag_printf("[%u/11] %s => %s\n", g_checks[k].id, g_checks[k].name, result_str(r));
        if (r == DIAG_PASS) {
            pass_cnt++;
        } else if (r == DIAG_WARN) {
            warn_cnt++;
        } else {
            fail_cnt++;
        }
    }

    diag_printf("\n========================================================================\n");
    diag_printf("[ASIWIN-DIAG-SUMMARY] PASS=%u WARN=%u FAIL=%u\n", pass_cnt, warn_cnt, fail_cnt);
    diag_printf("========================================================================\n");

    diag_close_sinks();
    return (fail_cnt == 0u) ? 0 : 1;
}

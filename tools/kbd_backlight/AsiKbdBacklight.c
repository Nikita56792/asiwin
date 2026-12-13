/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * AsiKbdBacklight — Native Windows 11 ARM64 Keyboard Backlight Tray Slider & OSD
 *
 * Self-contained Win32 GUI utility for Apple Silicon MacBooks running Windows 11
 * (MacBook Air 15" M4 / Mac16,13 / T8132 and all ApplePower-supported MacBooks).
 *
 * Features:
 *   - Single-instance guard (Local\AsiKbdBacklightTray)
 *   - Dynamic system tray icon & tooltip ("Keyboard Backlight: XX%")
 *   - Modern Windows 11 dark-mode borderless popup flyout with smooth 0..255
 *     (0..100%) slider (30 ms throttled real-time updates), Off/50%/100% presets,
 *     Auto (ALS) toggle, and F5/F6 + Fn+Esc hotkey hint
 *   - Translucent, non-activating bottom-center OSD overlay (1.2 s auto-hide)
 *     triggered whenever hardware F5/F6 keys or external tools change brightness
 *   - Right-click tray menu (Open Controls, Auto Brightness (ALS), Off, 50%, 100%, Exit)
 *   - Graceful fallback when \\.\ApplePowerSMC is unavailable or read-only
 *
 * Kernel IOCTL ABI (matches drivers/apple-power/win/apple_power_win.h):
 *   Device: \\.\ApplePowerSMC
 *   IOCTL_APPLE_POWER_GET_BACKLIGHT = CTL_CODE(0x8000, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
 *   IOCTL_APPLE_POWER_SET_BACKLIGHT = CTL_CODE(0x8000, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <commctrl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* ==========================================================================
 * ApplePower SMC Keyboard Backlight IOCTL Contract (Exact Byte-for-Byte ABI)
 * ========================================================================== */

#define APPLE_POWER_SMC_DEVICE_PATH            L"\\\\.\\ApplePowerSMC"
#define FILE_DEVICE_APPLE_POWER                0x8000u

#define IOCTL_APPLE_POWER_GET_BACKLIGHT \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x801u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_POWER_SET_BACKLIGHT \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x802u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define APPLE_POWER_BL_FLAG_AUTO_ENABLED       0x00000001u
#define APPLE_POWER_BL_FLAG_LID_SUSPENDED      0x00000002u
#define APPLE_POWER_BL_FLAG_HW_SUPPORTED       0x00000004u

#define APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS  0x00000001u
#define APPLE_POWER_BL_SET_FLAG_ENABLE_AUTO    0x00000002u
#define APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO   0x00000004u

typedef struct _APPLE_POWER_BACKLIGHT_STATE {
    uint32_t Level;              /* Current keyboard backlight level (0..255) */
    uint32_t SavedLevel;         /* Saved brightness while lid closed / suspended */
    uint32_t RecommendedAutoLvl; /* Auto-backlight level from ALS lux (0..255) */
    uint32_t Flags;              /* Bitmask of APPLE_POWER_BL_FLAG_* */
} APPLE_POWER_BACKLIGHT_STATE;

typedef struct _APPLE_POWER_BACKLIGHT_SET_REQUEST {
    uint32_t Level;              /* Requested keyboard backlight level (0..255) */
    uint32_t FadeMs;             /* Smooth fade duration in ms (0..65535) */
    uint32_t Flags;              /* Bitmask of APPLE_POWER_BL_SET_FLAG_* */
} APPLE_POWER_BACKLIGHT_SET_REQUEST;

typedef char asi_bl_assert_state_sz[(sizeof(APPLE_POWER_BACKLIGHT_STATE) == 16u) ? 1 : -1];
typedef char asi_bl_assert_setreq_sz[(sizeof(APPLE_POWER_BACKLIGHT_SET_REQUEST) == 12u) ? 1 : -1];

/* ==========================================================================
 * Application Identifiers, Messages, Timers & Theme Colors
 * ========================================================================== */

#define ASI_MUTEX_NAME              L"Local\\AsiKbdBacklightTray"
#define ASI_MAIN_WND_CLASS          L"AsiKbdBacklightMainWnd"
#define ASI_FLYOUT_WND_CLASS        L"AsiKbdBacklightFlyoutWnd"
#define ASI_OSD_WND_CLASS           L"AsiKbdBacklightOsdWnd"

#define WM_APP_TRAY                 (WM_APP + 1)
#define WM_APP_SHOW_FLYOUT          (WM_APP + 2)
#define WM_APP_QUIT                 (WM_APP + 3)

#define TRAY_ICON_ID                1u

#define TIMER_POLL_BACKLIGHT        1u
#define TIMER_SLIDER_FLUSH          2u
#define TIMER_OSD_HIDE              3u
#define TIMER_OSD_FADE              4u

#define POLL_INTERVAL_MS            150u
#define RECONNECT_BACKOFF_MS        2000u
#define SLIDER_THROTTLE_MS          30u
#define SELF_WRITE_SUPPRESS_OSD_MS  450u
#define OSD_DISPLAY_MS              1200u
#define OSD_FADE_STEP_MS            20u
#define OSD_ALPHA_MAX               232u
#define OSD_ALPHA_STEP              38u

/* Flyout Control IDs */
#define IDC_SLIDER                  1001
#define IDC_BTN_OFF                 1002
#define IDC_BTN_50                  1003
#define IDC_BTN_100                 1004
#define IDC_CHK_AUTO                1005

/* Context Menu IDs */
#define IDM_OPEN                    2001
#define IDM_AUTO_ALS                2002
#define IDM_PRESET_OFF              2003
#define IDM_PRESET_50               2004
#define IDM_PRESET_100              2005
#define IDM_EXIT                    2006

/* DWM constants (loaded dynamically from dwmapi.dll) */
#define ASI_DWMWA_USE_IMMERSIVE_DARK_MODE  20u
#define ASI_DWMWA_WINDOW_CORNER_PREFERENCE 33u
#define ASI_DWMWA_BORDER_COLOR             34u
#define ASI_DWMWCP_ROUND                   2u

/* Windows 11 Fluent Dark Palette */
#define CLR_BG                      RGB(32, 32, 36)
#define CLR_OSD_BG                  RGB(24, 24, 28)
#define CLR_BORDER                  RGB(68, 68, 76)
#define CLR_BTN_BG                  RGB(46, 46, 52)
#define CLR_BTN_HOVER               RGB(58, 58, 66)
#define CLR_BTN_PRESSED             RGB(38, 38, 44)
#define CLR_BTN_ACTIVE_BG           RGB(36, 62, 78)
#define CLR_TRACK_BG                RGB(68, 68, 76)
#define CLR_ACCENT                  RGB(96, 205, 255)
#define CLR_ACCENT_HOVER            RGB(128, 218, 255)
#define CLR_THUMB_RING              RGB(68, 68, 74)
#define CLR_TEXT_PRIMARY            RGB(243, 243, 245)
#define CLR_TEXT_MUTED              RGB(160, 160, 170)
#define CLR_TEXT_WARN               RGB(252, 211, 77)
#define CLR_SEG_EMPTY               RGB(56, 56, 64)

/* ==========================================================================
 * Dynamic DPI & DWM Helpers (Zero Hard Optional DLL Imports)
 * ========================================================================== */

typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
typedef BOOL    (WINAPI *PFN_SetProcessDpiAwarenessContext)(HANDLE);
typedef UINT    (WINAPI *PFN_GetDpiForWindow)(HWND);
typedef BOOL    (WINAPI *PFN_SetProcessDPIAware)(void);
typedef HRESULT (WINAPI *PFN_GetDpiForMonitor)(HMONITOR, int, UINT *, UINT *);

static PFN_DwmSetWindowAttribute g_pDwmSetWindowAttribute = NULL;
static PFN_GetDpiForWindow       g_pGetDpiForWindow       = NULL;
static PFN_GetDpiForMonitor      g_pGetDpiForMonitor      = NULL;

static void InitDynamicApis(void)
{
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        PFN_SetProcessDpiAwarenessContext pSetDpiCtx =
            (PFN_SetProcessDpiAwarenessContext)(void *)GetProcAddress(
                hUser32, "SetProcessDpiAwarenessContext");
        if (pSetDpiCtx) {
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (HANDLE)-4 */
            if (!pSetDpiCtx((HANDLE)(INT_PTR)-4)) {
                /* Fallback to DPI_AWARENESS_CONTEXT_SYSTEM_AWARE = (HANDLE)-2 */
                (void)pSetDpiCtx((HANDLE)(INT_PTR)-2);
            }
        } else {
            PFN_SetProcessDPIAware pAware =
                (PFN_SetProcessDPIAware)(void *)GetProcAddress(
                    hUser32, "SetProcessDPIAware");
            if (pAware) {
                (void)pAware();
            }
        }
        g_pGetDpiForWindow = (PFN_GetDpiForWindow)(void *)GetProcAddress(
            hUser32, "GetDpiForWindow");
    }

    HMODULE hShcore = LoadLibraryW(L"shcore.dll");
    if (hShcore) {
        g_pGetDpiForMonitor = (PFN_GetDpiForMonitor)(void *)GetProcAddress(
            hShcore, "GetDpiForMonitor");
    }

    HMODULE hDwm = LoadLibraryW(L"dwmapi.dll");
    if (hDwm) {
        g_pDwmSetWindowAttribute =
            (PFN_DwmSetWindowAttribute)(void *)GetProcAddress(
                hDwm, "DwmSetWindowAttribute");
    }
}

static UINT GetMonitorDpiSafe(HMONITOR hMon, HWND fallbackWnd)
{
    if (g_pGetDpiForMonitor && hMon) {
        UINT dx = 0, dy = 0;
        /* MDT_EFFECTIVE_DPI = 0 */
        if (SUCCEEDED(g_pGetDpiForMonitor(hMon, 0, &dx, &dy)) &&
            dx >= 72u && dx <= 480u) {
            return dx;
        }
    }
    if (g_pGetDpiForWindow && fallbackWnd) {
        UINT dpi = g_pGetDpiForWindow(fallbackWnd);
        if (dpi >= 72u && dpi <= 480u) {
            return dpi;
        }
    }
    HDC hdc = GetDC(NULL);
    UINT dpi = 96u;
    if (hdc) {
        int lx = GetDeviceCaps(hdc, LOGPIXELSX);
        if (lx >= 72 && lx <= 480) {
            dpi = (UINT)lx;
        }
        ReleaseDC(NULL, hdc);
    }
    return dpi;
}

static UINT GetWindowDpiSafe(HWND hwnd)
{
    HMONITOR hMon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : NULL;
    return GetMonitorDpiSafe(hMon, hwnd);
}

static int ScaleDpi(int px, UINT dpi)
{
    return MulDiv(px, (int)dpi, 96);
}

static void ApplyWin11DarkRoundedFrame(HWND hwnd)
{
    if (!g_pDwmSetWindowAttribute || !hwnd) {
        return;
    }
    BOOL dark = TRUE;
    DWORD corner = ASI_DWMWCP_ROUND;
    COLORREF border = CLR_BORDER;
    (void)g_pDwmSetWindowAttribute(hwnd, ASI_DWMWA_USE_IMMERSIVE_DARK_MODE,
                                   &dark, sizeof(dark));
    (void)g_pDwmSetWindowAttribute(hwnd, ASI_DWMWA_WINDOW_CORNER_PREFERENCE,
                                   &corner, sizeof(corner));
    (void)g_pDwmSetWindowAttribute(hwnd, ASI_DWMWA_BORDER_COLOR,
                                   &border, sizeof(border));
}

/* ==========================================================================
 * Application State
 * ========================================================================== */

typedef struct _APP_STATE {
    HINSTANCE hInst;
    HANDLE    hMutex;
    HWND      hwndMain;
    HWND      hwndFlyout;
    HWND      hwndOsd;

    /* Flyout child controls */
    HWND      hwndSlider;
    HWND      hwndBtnOff;
    HWND      hwndBtn50;
    HWND      hwndBtn100;
    HWND      hwndChkAuto;
    int       hoverCtrlId;

    /* GDI resources */
    HICON     hTrayIcon;
    int       trayIconBucket;
    HBRUSH    hBrBg;
    HFONT     hFontTitle;
    HFONT     hFontPct;
    HFONT     hFontBody;
    HFONT     hFontSmall;
    UINT      flyoutDpi;
    UINT      osdDpi;

    /* Tray state */
    UINT      wmTaskbarCreated;
    BOOL      trayAdded;
    wchar_t   lastTooltip[128];

    /* Backlight state */
    BOOL      devAvailable;
    BOOL      readOnly;
    BOOL      haveInitialPoll;
    uint32_t  level;              /* 0..255 */
    uint32_t  recommendedAutoLvl; /* 0..255 */
    uint32_t  flags;              /* APPLE_POWER_BL_FLAG_* */
    DWORD     lastError;

    /* Timing & throttling */
    ULONGLONG lastReconnectTryMs;
    ULONGLONG lastWriteMs;
    ULONGLONG lastSelfWriteMs;
    ULONGLONG lastFlyoutHideMs;
    BOOL      sliderDirty;
    uint32_t  pendingSliderLevel;
    BOOL      draggingSlider;

    /* OSD state */
    BOOL      osdVisible;
    BYTE      osdAlpha;
    uint32_t  osdLevel;
} APP_STATE;

static APP_STATE g_app;

/* ==========================================================================
 * Brightness Level <-> Percentage Conversion (Matches AppleInput 1.0.0.18)
 * ========================================================================== */

static uint32_t LevelToPct(uint32_t level)
{
    if (level > 255u) {
        level = 255u;
    }
    return (level * 100u + 127u) / 255u;
}

static uint32_t PctToLevel(uint32_t pct)
{
    if (pct > 100u) {
        pct = 100u;
    }
    return (pct * 255u + 50u) / 100u;
}

/* ==========================================================================
 * \\.\ApplePowerSMC IOCTL Transport (Stateless Open/Close for PnP Safety)
 * ========================================================================== */

static BOOL QueryBacklightState(APPLE_POWER_BACKLIGHT_STATE *outState, DWORD *outErr)
{
    HANDLE hDev;
    DWORD bytesRet = 0;
    BOOL ok;

    memset(outState, 0, sizeof(*outState));
    if (outErr) {
        *outErr = ERROR_SUCCESS;
    }

    hDev = CreateFileW(
        APPLE_POWER_SMC_DEVICE_PATH,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (hDev == INVALID_HANDLE_VALUE) {
        if (outErr) {
            *outErr = GetLastError();
        }
        return FALSE;
    }

    ok = DeviceIoControl(
        hDev,
        IOCTL_APPLE_POWER_GET_BACKLIGHT,
        NULL,
        0,
        outState,
        (DWORD)sizeof(*outState),
        &bytesRet,
        NULL);
    if (!ok || bytesRet < sizeof(*outState)) {
        if (outErr) {
            *outErr = ok ? ERROR_INVALID_DATA : GetLastError();
        }
        CloseHandle(hDev);
        return FALSE;
    }

    CloseHandle(hDev);
    if (outState->Level > 255u) {
        outState->Level = 255u;
    }
    if (outState->RecommendedAutoLvl > 255u) {
        outState->RecommendedAutoLvl = 255u;
    }
    return TRUE;
}

static BOOL SetBacklightState(uint32_t level, uint32_t fadeMs, uint32_t flags, DWORD *outErr)
{
    HANDLE hDev;
    APPLE_POWER_BACKLIGHT_SET_REQUEST req;
    DWORD bytesRet = 0;
    BOOL ok;

    if (outErr) {
        *outErr = ERROR_SUCCESS;
    }

    hDev = CreateFileW(
        APPLE_POWER_SMC_DEVICE_PATH,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (hDev == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            g_app.readOnly = TRUE;
        }
        if (outErr) {
            *outErr = err;
        }
        return FALSE;
    }

    req.Level  = (level > 255u) ? 255u : level;
    req.FadeMs = (fadeMs > 65535u) ? 65535u : fadeMs;
    req.Flags  = flags;

    ok = DeviceIoControl(
        hDev,
        IOCTL_APPLE_POWER_SET_BACKLIGHT,
        &req,
        (DWORD)sizeof(req),
        NULL,
        0,
        &bytesRet,
        NULL);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            g_app.readOnly = TRUE;
        }
        if (outErr) {
            *outErr = err;
        }
        CloseHandle(hDev);
        return FALSE;
    }

    g_app.readOnly = FALSE;
    CloseHandle(hDev);
    return TRUE;
}

/* ==========================================================================
 * Programmatic 32-bit ARGB Tray Icon (MacBook Keyboard Backlight Glyph)
 * ========================================================================== */

static void PutPixelAlpha(uint32_t *px, int w, int h, int x, int y,
                          BYTE r, BYTE g, BYTE b, BYTE a)
{
    if (x < 0 || y < 0 || x >= w || y >= h || a == 0) {
        return;
    }
    /* Windows DIB is bottom-up when biHeight > 0; we use top-down (biHeight < 0) */
    uint32_t dst = px[y * w + x];
    BYTE da = (BYTE)(dst >> 24);
    if (a >= da) {
        px[y * w + x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) |
                        ((uint32_t)g << 8)  | (uint32_t)b;
    }
}

static void DrawThickLineARGB(uint32_t *px, int w, int h,
                              int x0, int y0, int x1, int y1,
                              int radius, BYTE r, BYTE g, BYTE b, BYTE a)
{
    int dx = x1 - x0;
    int dy = y1 - y0;
    int steps = (dx < 0 ? -dx : dx);
    int ady = (dy < 0 ? -dy : dy);
    if (ady > steps) {
        steps = ady;
    }
    if (steps == 0) {
        steps = 1;
    }
    for (int i = 0; i <= steps; ++i) {
        int cx = x0 + (dx * i) / steps;
        int cy = y0 + (dy * i) / steps;
        for (int oy = -radius; oy <= radius; ++oy) {
            for (int ox = -radius; ox <= radius; ++ox) {
                if (ox * ox + oy * oy <= radius * radius + 1) {
                    PutPixelAlpha(px, w, h, cx + ox, cy + oy, r, g, b, a);
                }
            }
        }
    }
}

/* bucket: -1 = unavailable, 0 = 0%, 1 = 1..49%, 2 = 50..100% */
static HICON CreateBacklightTrayIcon(int bucket)
{
    const int W = 32;
    const int H = 32;
    BITMAPV5HEADER bi;
    void *bits = NULL;
    HDC hdcScreen = GetDC(NULL);
    HBITMAP hColor = NULL;
    HBITMAP hMask = NULL;
    HICON hIcon = NULL;

    memset(&bi, 0, sizeof(bi));
    bi.bV5Size        = sizeof(bi);
    bi.bV5Width       = W;
    bi.bV5Height      = -H; /* top-down */
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000u;
    bi.bV5GreenMask   = 0x0000FF00u;
    bi.bV5BlueMask    = 0x000000FFu;
    bi.bV5AlphaMask   = 0xFF000000u;

    hColor = CreateDIBSection(hdcScreen, (const BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (hdcScreen) {
        ReleaseDC(NULL, hdcScreen);
    }
    if (!hColor || !bits) {
        if (hColor) DeleteObject(hColor);
        return LoadIconW(NULL, IDI_APPLICATION);
    }

    uint32_t *px = (uint32_t *)bits;
    memset(px, 0, (size_t)(W * H) * sizeof(uint32_t));

    /* Base color & ray intensity by brightness bucket */
    BYTE barR = 235, barG = 238, barB = 245, barA = 255;
    BYTE rayR = 96,  rayG = 205, rayB = 255, rayA = 255;

    if (bucket < 0) {
        barR = 145; barG = 145; barB = 152; barA = 220;
        rayR = 145; rayG = 145; rayB = 152; rayA = 140;
    } else if (bucket == 0) {
        barR = 175; barG = 178; barB = 186; barA = 230;
        rayR = 120; rayG = 122; rayB = 130; rayA = 110;
    } else if (bucket == 1) {
        barR = 235; barG = 238; barB = 245; barA = 255;
        rayR = 165; rayG = 220; rayB = 255; rayA = 215;
    } else {
        barR = 255; barG = 255; barB = 255; barA = 255;
        rayR = 96;  rayG = 205; rayB = 255; rayA = 255;
    }

    /* Horizontal keyboard base bar (macOS keyboard-backlight glyph) */
    DrawThickLineARGB(px, W, H, 10, 24, 22, 24, 1, barR, barG, barB, barA);
    /* Left & right small flat dash */
    DrawThickLineARGB(px, W, H, 3, 24, 6, 24, 1, rayR, rayG, rayB, rayA);
    DrawThickLineARGB(px, W, H, 26, 24, 29, 24, 1, rayR, rayG, rayB, rayA);

    /* Five radiating rays (top, upper-left, upper-right, low-left, low-right) */
    int rayLen = (bucket >= 2) ? 6 : 4;
    /* Top center ray */
    DrawThickLineARGB(px, W, H, 16, 15 - rayLen, 16, 15, 1, rayR, rayG, rayB, rayA);
    /* Upper-left & upper-right rays */
    DrawThickLineARGB(px, W, H, 10 - (rayLen / 2), 17 - (rayLen / 2), 11, 18, 1, rayR, rayG, rayB, rayA);
    DrawThickLineARGB(px, W, H, 22 + (rayLen / 2), 17 - (rayLen / 2), 21, 18, 1, rayR, rayG, rayB, rayA);
    /* Lower-left & lower-right rays */
    DrawThickLineARGB(px, W, H, 5, 20, 8, 21, 1, rayR, rayG, rayB, rayA);
    DrawThickLineARGB(px, W, H, 27, 20, 24, 21, 1, rayR, rayG, rayB, rayA);

    /* Subtle status dot if unavailable */
    if (bucket < 0) {
        DrawThickLineARGB(px, W, H, 25, 7, 25, 7, 3, 252, 185, 65, 255);
    }

    hMask = CreateBitmap(W, H, 1, 1, NULL);
    if (hMask) {
        ICONINFO ii;
        memset(&ii, 0, sizeof(ii));
        ii.fIcon    = TRUE;
        ii.hbmMask  = hMask;
        ii.hbmColor = hColor;
        hIcon = CreateIconIndirect(&ii);
        DeleteObject(hMask);
    }
    DeleteObject(hColor);

    return hIcon ? hIcon : LoadIconW(NULL, IDI_APPLICATION);
}

static int ComputeIconBucket(void)
{
    if (!g_app.devAvailable) {
        return -1;
    }
    uint32_t pct = LevelToPct(g_app.level);
    if (pct == 0u) {
        return 0;
    }
    if (pct < 50u) {
        return 1;
    }
    return 2;
}

static void UpdateTrayIconAndTooltip(BOOL force)
{
    wchar_t tip[128];
    int bucket = ComputeIconBucket();
    BOOL iconChanged = (bucket != g_app.trayIconBucket) || (g_app.hTrayIcon == NULL);

    if (!g_app.devAvailable) {
        swprintf(tip, 128, L"Keyboard Backlight: ApplePowerSMC unavailable");
    } else if (g_app.readOnly) {
        swprintf(tip, 128, L"Keyboard Backlight: %u%% (Read-only)",
                 (unsigned)LevelToPct(g_app.level));
    } else if ((g_app.flags & APPLE_POWER_BL_FLAG_AUTO_ENABLED) != 0u) {
        swprintf(tip, 128, L"Keyboard Backlight: %u%% (Auto)",
                 (unsigned)LevelToPct(g_app.level));
    } else {
        swprintf(tip, 128, L"Keyboard Backlight: %u%%",
                 (unsigned)LevelToPct(g_app.level));
    }

    if (!force && !iconChanged && wcscmp(tip, g_app.lastTooltip) == 0 && g_app.trayAdded) {
        return;
    }

    if (iconChanged) {
        HICON newIcon = CreateBacklightTrayIcon(bucket);
        if (g_app.hTrayIcon) {
            DestroyIcon(g_app.hTrayIcon);
        }
        g_app.hTrayIcon = newIcon;
        g_app.trayIconBucket = bucket;
    }

    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g_app.hwndMain;
    nid.uID              = TRAY_ICON_ID;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon            = g_app.hTrayIcon;
    wcsncpy(nid.szTip, tip, 127);
    nid.szTip[127] = L'\0';

    if (!g_app.trayAdded) {
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            g_app.trayAdded = TRUE;
        }
    } else {
        if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
            if (Shell_NotifyIconW(NIM_ADD, &nid)) {
                g_app.trayAdded = TRUE;
            }
        }
    }
    wcsncpy(g_app.lastTooltip, tip, 127);
    g_app.lastTooltip[127] = L'\0';
}

static void RemoveTrayIcon(void)
{
    if (!g_app.trayAdded) {
        return;
    }
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd   = g_app.hwndMain;
    nid.uID    = TRAY_ICON_ID;
    (void)Shell_NotifyIconW(NIM_DELETE, &nid);
    g_app.trayAdded = FALSE;
}

/* ==========================================================================
 * Small Vector Icon Helper (Used in Flyout Slider Ends & OSD)
 * ========================================================================== */

static void DrawBacklightGlyphGdi(HDC hdc, int cx, int cy, int r, COLORREF clr, BOOL full)
{
    HPEN pen = CreatePen(PS_SOLID, (r >= 9) ? 2 : 1, clr);
    HPEN oldPen = (HPEN)SelectObject(hdc, pen);

    /* Horizontal keyboard line */
    int bw = (r * 55) / 100;
    int by = cy + (r * 45) / 100;
    MoveToEx(hdc, cx - bw, by, NULL);
    LineTo(hdc, cx + bw + 1, by);

    /* Side ticks */
    int sx0 = cx - r;
    int sx1 = cx - bw - (r >= 8 ? 3 : 2);
    if (sx1 > sx0) {
        MoveToEx(hdc, sx0, by, NULL);
        LineTo(hdc, sx1 + 1, by);
        MoveToEx(hdc, cx + bw + (r >= 8 ? 3 : 2), by, NULL);
        LineTo(hdc, cx + r + 1, by);
    }

    /* Rays radiating upward from (cx, by) */
    int rIn  = (r * 45) / 100;
    int rOut = full ? r : (r * 72) / 100;
    /* Top vertical */
    MoveToEx(hdc, cx, by - rIn, NULL);
    LineTo(hdc, cx, by - rOut - 1);
    /* +/- 45 deg */
    int dIn  = (rIn * 71) / 100;
    int dOut = (rOut * 71) / 100;
    MoveToEx(hdc, cx - dIn, by - dIn, NULL);
    LineTo(hdc, cx - dOut, by - dOut);
    MoveToEx(hdc, cx + dIn, by - dIn, NULL);
    LineTo(hdc, cx + dOut, by - dOut);

    SelectObject(hdc, oldPen);
    DeleteObject(pen);
}

/* ==========================================================================
 * Fonts (DPI-Scaled Segoe UI)
 * ========================================================================== */

static void RebuildFonts(UINT dpi)
{
    if (g_app.hFontTitle) DeleteObject(g_app.hFontTitle);
    if (g_app.hFontPct)   DeleteObject(g_app.hFontPct);
    if (g_app.hFontBody)  DeleteObject(g_app.hFontBody);
    if (g_app.hFontSmall) DeleteObject(g_app.hFontSmall);

    g_app.hFontTitle = CreateFontW(
        -ScaleDpi(15, dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_app.hFontPct = CreateFontW(
        -ScaleDpi(16, dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_app.hFontBody = CreateFontW(
        -ScaleDpi(13, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_app.hFontSmall = CreateFontW(
        -ScaleDpi(11, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

/* ==========================================================================
 * Translucent Rounded On-Screen Display (OSD) Overlay
 * ========================================================================== */

static void ShowBacklightOsd(uint32_t level)
{
    if (!g_app.hwndOsd) {
        return;
    }

    g_app.osdLevel = (level > 255u) ? 255u : level;
    g_app.osdAlpha = OSD_ALPHA_MAX;
    KillTimer(g_app.hwndOsd, TIMER_OSD_FADE);

    /* Position at bottom-center of primary monitor work area */
    POINT origin = { 0, 0 };
    HMONITOR hMon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        mi.rcWork.left   = 0;
        mi.rcWork.top    = 0;
        mi.rcWork.right  = GetSystemMetrics(SM_CXSCREEN);
        mi.rcWork.bottom = GetSystemMetrics(SM_CYSCREEN) - 48;
    }

    UINT dpi = GetMonitorDpiSafe(hMon, g_app.hwndOsd);
    if (dpi != g_app.osdDpi) {
        g_app.osdDpi = dpi;
    }
    int osdW   = ScaleDpi(272, dpi);
    int osdH   = ScaleDpi(78, dpi);
    int margin = ScaleDpi(44, dpi);
    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - osdW) / 2;
    int y = mi.rcWork.bottom - osdH - margin;
    if (y < mi.rcWork.top + 8) {
        y = mi.rcWork.top + 8;
    }

    SetLayeredWindowAttributes(g_app.hwndOsd, 0, g_app.osdAlpha, LWA_ALPHA);
    SetWindowPos(g_app.hwndOsd, HWND_TOPMOST, x, y, osdW, osdH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    g_app.osdVisible = TRUE;
    InvalidateRect(g_app.hwndOsd, NULL, FALSE);
    UpdateWindow(g_app.hwndOsd);

    SetTimer(g_app.hwndOsd, TIMER_OSD_HIDE, OSD_DISPLAY_MS, NULL);
}

static void PaintOsdWindow(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP oldBmp = (HBITMAP)SelectObject(memDc, memBmp);
    UINT dpi = g_app.osdDpi ? g_app.osdDpi : GetWindowDpiSafe(hwnd);

    /* Background fill + subtle border */
    HBRUSH hBg = CreateSolidBrush(CLR_OSD_BG);
    FillRect(memDc, &rc, hBg);
    DeleteObject(hBg);

    HPEN hBorderPen = CreatePen(PS_SOLID, 1, CLR_BORDER);
    HBRUSH hNullBr = (HBRUSH)GetStockObject(NULL_BRUSH);
    HPEN oldPen = (HPEN)SelectObject(memDc, hBorderPen);
    HBRUSH oldBr = (HBRUSH)SelectObject(memDc, hNullBr);
    Rectangle(memDc, 0, 0, w, h);
    SelectObject(memDc, oldBr);
    SelectObject(memDc, oldPen);
    DeleteObject(hBorderPen);

    SetBkMode(memDc, TRANSPARENT);

    int padX = ScaleDpi(18, dpi);
    int padY = ScaleDpi(14, dpi);
    int iconR = ScaleDpi(9, dpi);

    /* Keyboard backlight icon */
    DrawBacklightGlyphGdi(memDc, padX + iconR, padY + ScaleDpi(10, dpi),
                          iconR, CLR_ACCENT, g_app.osdLevel > 0u);

    /* Title ("Keyboard Backlight") */
    HFONT oldFont = (HFONT)SelectObject(memDc, g_app.hFontTitle);
    SetTextColor(memDc, CLR_TEXT_PRIMARY);
    RECT rcTitle = { padX + iconR * 2 + ScaleDpi(10, dpi), padY,
                     w - padX - ScaleDpi(46, dpi), padY + ScaleDpi(24, dpi) };
    DrawTextW(memDc, L"Keyboard Backlight", -1, &rcTitle,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    /* Percentage text ("XX%") */
    uint32_t pct = LevelToPct(g_app.osdLevel);
    wchar_t pctBuf[16];
    swprintf(pctBuf, 16, L"%u%%", (unsigned)pct);
    SelectObject(memDc, g_app.hFontPct);
    SetTextColor(memDc, (pct > 0u) ? CLR_ACCENT : CLR_TEXT_MUTED);
    RECT rcPct = { w - padX - ScaleDpi(52, dpi), padY,
                   w - padX, padY + ScaleDpi(24, dpi) };
    DrawTextW(memDc, pctBuf, -1, &rcPct, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(memDc, oldFont);

    /* 10-segment sleek progress bar (supports fractional fill for smooth levels) */
    const int segCount = 10;
    int barTop = h - ScaleDpi(24, dpi);
    int barH   = ScaleDpi(10, dpi);
    int gap    = ScaleDpi(4, dpi);
    int totalW = w - padX * 2;
    int segW   = (totalW - gap * (segCount - 1)) / segCount;
    int corner = ScaleDpi(3, dpi);

    HBRUSH hBrEmpty  = CreateSolidBrush(CLR_SEG_EMPTY);
    HBRUSH hBrAccent = CreateSolidBrush(CLR_ACCENT);
    HPEN   hNullPen  = (HPEN)GetStockObject(NULL_PEN);
    SelectObject(memDc, hNullPen);

    for (int i = 0; i < segCount; ++i) {
        int sx = padX + i * (segW + gap);
        int segMin = i * 10;
        int segMax = (i + 1) * 10;

        SelectObject(memDc, hBrEmpty);
        RoundRect(memDc, sx, barTop, sx + segW + 1, barTop + barH + 1, corner, corner);

        if ((int)pct >= segMax) {
            SelectObject(memDc, hBrAccent);
            RoundRect(memDc, sx, barTop, sx + segW + 1, barTop + barH + 1, corner, corner);
        } else if ((int)pct > segMin) {
            int fillW = (segW * ((int)pct - segMin)) / 10;
            if (fillW < 2) fillW = 2;
            SelectObject(memDc, hBrAccent);
            RoundRect(memDc, sx, barTop, sx + fillW + 1, barTop + barH + 1, corner, corner);
        }
    }

    DeleteObject(hBrEmpty);
    DeleteObject(hBrAccent);

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK OsdWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_PAINT:
        PaintOsdWindow(hwnd);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_TIMER:
        if (wParam == TIMER_OSD_HIDE) {
            KillTimer(hwnd, TIMER_OSD_HIDE);
            SetTimer(hwnd, TIMER_OSD_FADE, OSD_FADE_STEP_MS, NULL);
            return 0;
        }
        if (wParam == TIMER_OSD_FADE) {
            if (g_app.osdAlpha <= OSD_ALPHA_STEP) {
                g_app.osdAlpha = 0;
                KillTimer(hwnd, TIMER_OSD_FADE);
                ShowWindow(hwnd, SW_HIDE);
                g_app.osdVisible = FALSE;
            } else {
                g_app.osdAlpha = (BYTE)(g_app.osdAlpha - OSD_ALPHA_STEP);
                SetLayeredWindowAttributes(hwnd, 0, g_app.osdAlpha, LWA_ALPHA);
            }
            return 0;
        }
        break;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ==========================================================================
 * High-Level Backlight Actions (Slider, Presets, Auto ALS)
 * ========================================================================== */

static void SyncFlyoutControls(void);

static void ApplyManualLevel(uint32_t level, uint32_t fadeMs, BOOL updateSlider)
{
    DWORD err = ERROR_SUCCESS;
    if (level > 255u) {
        level = 255u;
    }

    g_app.lastWriteMs     = GetTickCount64();
    g_app.lastSelfWriteMs = g_app.lastWriteMs;

    if (SetBacklightState(level, fadeMs, APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO, &err)) {
        g_app.devAvailable = TRUE;
        g_app.lastError    = ERROR_SUCCESS;
        g_app.level        = level;
        g_app.flags       &= ~APPLE_POWER_BL_FLAG_AUTO_ENABLED;
    } else {
        g_app.lastError = err;
        if (err != ERROR_ACCESS_DENIED) {
            g_app.devAvailable = FALSE;
        }
    }

    UpdateTrayIconAndTooltip(FALSE);
    if (updateSlider) {
        SyncFlyoutControls();
    } else if (g_app.hwndFlyout && IsWindowVisible(g_app.hwndFlyout)) {
        InvalidateRect(g_app.hwndFlyout, NULL, FALSE);
        if (g_app.hwndBtnOff)  InvalidateRect(g_app.hwndBtnOff, NULL, FALSE);
        if (g_app.hwndBtn50)   InvalidateRect(g_app.hwndBtn50, NULL, FALSE);
        if (g_app.hwndBtn100)  InvalidateRect(g_app.hwndBtn100, NULL, FALSE);
        if (g_app.hwndChkAuto) InvalidateRect(g_app.hwndChkAuto, NULL, FALSE);
    }
}

static void ToggleAutoAls(void)
{
    BOOL currentlyAuto = (g_app.flags & APPLE_POWER_BL_FLAG_AUTO_ENABLED) != 0u;
    DWORD err = ERROR_SUCCESS;
    uint32_t flags;
    uint32_t level = g_app.level;
    uint32_t fadeMs;

    if (!currentlyAuto) {
        flags  = APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS | APPLE_POWER_BL_SET_FLAG_ENABLE_AUTO;
        fadeMs = 200u;
    } else {
        flags  = APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO;
        fadeMs = 0u;
    }

    g_app.lastWriteMs     = GetTickCount64();
    g_app.lastSelfWriteMs = g_app.lastWriteMs;

    if (SetBacklightState(level, fadeMs, flags, &err)) {
        APPLE_POWER_BACKLIGHT_STATE st;
        g_app.devAvailable = TRUE;
        g_app.lastError    = ERROR_SUCCESS;
        if (QueryBacklightState(&st, NULL)) {
            g_app.level              = st.Level;
            g_app.recommendedAutoLvl = st.RecommendedAutoLvl;
            g_app.flags              = st.Flags;
        } else if (!currentlyAuto) {
            g_app.flags |= APPLE_POWER_BL_FLAG_AUTO_ENABLED;
        } else {
            g_app.flags &= ~APPLE_POWER_BL_FLAG_AUTO_ENABLED;
        }
    } else {
        g_app.lastError = err;
        if (err != ERROR_ACCESS_DENIED) {
            g_app.devAvailable = FALSE;
        }
    }

    UpdateTrayIconAndTooltip(FALSE);
    SyncFlyoutControls();
}

static void FlushPendingSliderWrite(BOOL forceNow)
{
    if (!g_app.sliderDirty) {
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (!forceNow && (now - g_app.lastWriteMs) < SLIDER_THROTTLE_MS) {
        SetTimer(g_app.hwndFlyout, TIMER_SLIDER_FLUSH, SLIDER_THROTTLE_MS, NULL);
        return;
    }
    KillTimer(g_app.hwndFlyout, TIMER_SLIDER_FLUSH);
    g_app.sliderDirty = FALSE;
    ApplyManualLevel(g_app.pendingSliderLevel, 0u, FALSE);
}

/* ==========================================================================
 * Periodic Poll for External F5/F6 Changes & Reconnection
 * ========================================================================== */

static void PollBacklightTimerTick(void)
{
    ULONGLONG now = GetTickCount64();

    if (!g_app.devAvailable && g_app.haveInitialPoll &&
        (now - g_app.lastReconnectTryMs) < RECONNECT_BACKOFF_MS) {
        return;
    }

    APPLE_POWER_BACKLIGHT_STATE st;
    DWORD err = ERROR_SUCCESS;
    if (!QueryBacklightState(&st, &err)) {
        g_app.lastReconnectTryMs = now;
        g_app.lastError          = err;
        g_app.haveInitialPoll    = TRUE;
        if (g_app.devAvailable) {
            g_app.devAvailable = FALSE;
            UpdateTrayIconAndTooltip(FALSE);
            SyncFlyoutControls();
        }
        return;
    }

    BOOL wasAvailable = g_app.devAvailable;
    uint32_t prevLevel = g_app.level;
    uint32_t prevFlags = g_app.flags;

    g_app.devAvailable       = TRUE;
    g_app.lastError          = ERROR_SUCCESS;
    g_app.recommendedAutoLvl = st.RecommendedAutoLvl;
    g_app.flags              = st.Flags;

    /* Avoid fighting the user's thumb mid-drag */
    if (!g_app.draggingSlider && !g_app.sliderDirty) {
        g_app.level = st.Level;
    }

    if (!g_app.haveInitialPoll) {
        g_app.haveInitialPoll = TRUE;
        g_app.level           = st.Level;
        UpdateTrayIconAndTooltip(TRUE);
        SyncFlyoutControls();
        return;
    }

    if (!wasAvailable) {
        g_app.level = st.Level;
        UpdateTrayIconAndTooltip(TRUE);
        SyncFlyoutControls();
        return;
    }

    BOOL levelChanged = (st.Level != prevLevel);
    BOOL flagsChanged = (st.Flags != prevFlags);

    if (levelChanged || flagsChanged) {
        UpdateTrayIconAndTooltip(FALSE);
        if (!g_app.draggingSlider && !g_app.sliderDirty) {
            SyncFlyoutControls();
        }
    }

    /* Show sleek non-activating OSD whenever brightness changed externally (e.g. F5/F6) */
    if (levelChanged &&
        !g_app.draggingSlider &&
        !g_app.sliderDirty &&
        (now - g_app.lastSelfWriteMs) >= SELF_WRITE_SUPPRESS_OSD_MS) {
        ShowBacklightOsd(st.Level);
    }
}

/* ==========================================================================
 * Owner-Drawn Dark Buttons & Toggle Switch Subclass (Hover Tracking)
 * ========================================================================== */

static WNDPROC g_origBtnProc = NULL;

static LRESULT CALLBACK FlatBtnWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    int ctrlId = GetDlgCtrlID(hwnd);

    switch (msg) {
    case WM_MOUSEMOVE:
        if (g_app.hoverCtrlId != ctrlId) {
            g_app.hoverCtrlId = ctrlId;
            TRACKMOUSEEVENT tme;
            memset(&tme, 0, sizeof(tme));
            tme.cbSize    = sizeof(tme);
            tme.dwFlags   = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        break;

    case WM_MOUSELEAVE:
        if (g_app.hoverCtrlId == ctrlId) {
            g_app.hoverCtrlId = 0;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        break;

    default:
        break;
    }
    return CallWindowProcW(g_origBtnProc, hwnd, msg, wParam, lParam);
}

static void AttachFlatBtnHover(HWND hwndBtn)
{
    WNDPROC prev = (WNDPROC)SetWindowLongPtrW(
        hwndBtn, GWLP_WNDPROC, (LONG_PTR)FlatBtnWndProc);
    if (!g_origBtnProc && prev && prev != FlatBtnWndProc) {
        g_origBtnProc = prev;
    }
}

static void DrawOwnerPresetButton(const DRAWITEMSTRUCT *dis)
{
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    UINT dpi = g_app.flyoutDpi ? g_app.flyoutDpi : 96u;
    int ctrlId = (int)dis->CtlID;
    BOOL pressed  = (dis->itemState & ODS_SELECTED) != 0;
    BOOL focused  = (dis->itemState & ODS_FOCUS) != 0;
    BOOL disabled = (dis->itemState & ODS_DISABLED) != 0;
    BOOL hovered  = (g_app.hoverCtrlId == ctrlId) && !disabled;

    uint32_t pct = LevelToPct(g_app.level);
    BOOL isActive = FALSE;
    if (g_app.devAvailable) {
        if (ctrlId == IDC_BTN_OFF && pct == 0u)   isActive = TRUE;
        if (ctrlId == IDC_BTN_50  && pct == 50u)  isActive = TRUE;
        if (ctrlId == IDC_BTN_100 && pct == 100u) isActive = TRUE;
    }

    COLORREF fillClr = CLR_BTN_BG;
    COLORREF borderClr = CLR_BORDER;
    COLORREF textClr = disabled ? CLR_TEXT_MUTED : CLR_TEXT_PRIMARY;

    if (pressed) {
        fillClr = CLR_BTN_PRESSED;
    } else if (isActive) {
        fillClr   = hovered ? RGB(44, 76, 96) : CLR_BTN_ACTIVE_BG;
        borderClr = CLR_ACCENT;
        textClr   = CLR_ACCENT_HOVER;
    } else if (hovered) {
        fillClr = CLR_BTN_HOVER;
    }
    if (focused) {
        borderClr = CLR_ACCENT;
    }

    /* Paint parent bg first so rounded corners stay crisp */
    FillRect(hdc, &rc, g_app.hBrBg);

    int rad = ScaleDpi(6, dpi);
    HBRUSH hBr = CreateSolidBrush(fillClr);
    HPEN hPen  = CreatePen(PS_SOLID, 1, borderClr);
    HBRUSH oldBr = (HBRUSH)SelectObject(hdc, hBr);
    HPEN oldPen  = (HPEN)SelectObject(hdc, hPen);
    RoundRect(hdc, rc.left, rc.top, rc.left + w, rc.top + h, rad, rad);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(hBr);
    DeleteObject(hPen);

    wchar_t text[32];
    GetWindowTextW(dis->hwndItem, text, 32);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, textClr);
    HFONT oldFont = (HFONT)SelectObject(hdc, g_app.hFontBody);
    RECT tr = rc;
    DrawTextW(hdc, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, oldFont);
}

static void DrawOwnerAutoToggle(const DRAWITEMSTRUCT *dis)
{
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    UINT dpi = g_app.flyoutDpi ? g_app.flyoutDpi : 96u;
    BOOL disabled = (dis->itemState & ODS_DISABLED) != 0;
    BOOL focused  = (dis->itemState & ODS_FOCUS) != 0;
    BOOL hovered  = (g_app.hoverCtrlId == IDC_CHK_AUTO) && !disabled;
    BOOL checked  = g_app.devAvailable &&
                    ((g_app.flags & APPLE_POWER_BL_FLAG_AUTO_ENABLED) != 0u);

    FillRect(hdc, &rc, g_app.hBrBg);

    /* Subtle hover pill behind row */
    if (hovered || focused) {
        int rowRad = ScaleDpi(6, dpi);
        HBRUSH hRowBr = CreateSolidBrush(hovered ? RGB(42, 42, 48) : CLR_BG);
        HPEN hRowPen  = CreatePen(PS_SOLID, 1, focused ? CLR_ACCENT : RGB(42, 42, 48));
        HBRUSH ob = (HBRUSH)SelectObject(hdc, hRowBr);
        HPEN op   = (HPEN)SelectObject(hdc, hRowPen);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, rowRad, rowRad);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(hRowBr);
        DeleteObject(hRowPen);
    }

    /* Windows 11 pill toggle switch on the left */
    int swW = ScaleDpi(38, dpi);
    int swH = ScaleDpi(20, dpi);
    int swX = rc.left + ScaleDpi(4, dpi);
    int swY = rc.top + ((rc.bottom - rc.top) - swH) / 2;

    COLORREF trackFill   = checked ? CLR_ACCENT : CLR_BTN_BG;
    COLORREF trackBorder = checked ? CLR_ACCENT : (hovered ? RGB(140, 140, 150) : RGB(112, 112, 122));
    if (disabled) {
        trackFill   = CLR_BTN_BG;
        trackBorder = CLR_BORDER;
    }

    HBRUSH hTrackBr = CreateSolidBrush(trackFill);
    HPEN hTrackPen  = CreatePen(PS_SOLID, 1, trackBorder);
    HBRUSH oldBr    = (HBRUSH)SelectObject(hdc, hTrackBr);
    HPEN oldPen     = (HPEN)SelectObject(hdc, hTrackPen);
    RoundRect(hdc, swX, swY, swX + swW, swY + swH, swH, swH);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(hTrackBr);
    DeleteObject(hTrackPen);

    /* Circular knob inside toggle pill */
    int knobPad = ScaleDpi(4, dpi);
    int knobD   = swH - knobPad * 2;
    int knobX   = checked ? (swX + swW - knobPad - knobD) : (swX + knobPad);
    int knobY   = swY + knobPad;
    COLORREF knobClr = checked ? RGB(18, 22, 26) : (disabled ? CLR_BORDER : CLR_TEXT_PRIMARY);
    HBRUSH hKnobBr = CreateSolidBrush(knobClr);
    HPEN hKnobPen  = CreatePen(PS_SOLID, 1, knobClr);
    oldBr  = (HBRUSH)SelectObject(hdc, hKnobBr);
    oldPen = (HPEN)SelectObject(hdc, hKnobPen);
    Ellipse(hdc, knobX, knobY, knobX + knobD, knobY + knobD);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(hKnobBr);
    DeleteObject(hKnobPen);

    /* Label: "Auto (ALS)" + live status ("On" / "Off") */
    SetBkMode(hdc, TRANSPARENT);
    HFONT oldFont = (HFONT)SelectObject(hdc, g_app.hFontBody);
    SetTextColor(hdc, disabled ? CLR_TEXT_MUTED : CLR_TEXT_PRIMARY);
    RECT rcLbl = { swX + swW + ScaleDpi(10, dpi), rc.top, rc.right - ScaleDpi(6, dpi), rc.bottom };
    wchar_t label[64];
    if (g_app.devAvailable && checked) {
        swprintf(label, 64, L"Auto (ALS) — On (Rec: %u%%)",
                 (unsigned)LevelToPct(g_app.recommendedAutoLvl));
    } else {
        swprintf(label, 64, L"Auto (ALS)");
    }
    DrawTextW(hdc, label, -1, &rcLbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, oldFont);
}

/* ==========================================================================
 * Custom-Drawn Windows 11 Dark Trackbar (NM_CUSTOMDRAW)
 * ========================================================================== */

static LRESULT HandleSliderCustomDraw(LPNMCUSTOMDRAW cd)
{
    UINT dpi = g_app.flyoutDpi ? g_app.flyoutDpi : 96u;

    switch (cd->dwDrawStage) {
    case CDDS_PREPAINT: {
        RECT rcClient;
        GetClientRect(cd->hdr.hwndFrom, &rcClient);
        FillRect(cd->hdc, &rcClient, g_app.hBrBg);
        return CDRF_NOTIFYITEMDRAW;
    }

    case CDDS_ITEMPREPAINT:
        if (cd->dwItemSpec == TBCD_TICS) {
            return CDRF_SKIPDEFAULT;
        }
        if (cd->dwItemSpec == TBCD_CHANNEL) {
            RECT ch = cd->rc;
            int cy = (ch.top + ch.bottom) / 2;
            int th = ScaleDpi(4, dpi);
            if (th < 3) th = 3;
            int top = cy - th / 2;
            int bot = top + th;
            int rad = th;

            RECT thumbRc;
            memset(&thumbRc, 0, sizeof(thumbRc));
            SendMessageW(cd->hdr.hwndFrom, TBM_GETTHUMBRECT, 0, (LPARAM)&thumbRc);
            int thumbCx = (thumbRc.left + thumbRc.right) / 2;
            if (thumbCx < ch.left) thumbCx = ch.left;
            if (thumbCx > ch.right) thumbCx = ch.right;

            HPEN hNull = (HPEN)GetStockObject(NULL_PEN);
            HPEN oldPen = (HPEN)SelectObject(cd->hdc, hNull);

            /* Full background track */
            HBRUSH hTrk = CreateSolidBrush(CLR_TRACK_BG);
            HBRUSH oldBr = (HBRUSH)SelectObject(cd->hdc, hTrk);
            RoundRect(cd->hdc, ch.left, top, ch.right + 1, bot + 1, rad, rad);
            SelectObject(cd->hdc, oldBr);
            DeleteObject(hTrk);

            /* Active filled portion */
            if (thumbCx > ch.left && g_app.devAvailable) {
                HBRUSH hFill = CreateSolidBrush(CLR_ACCENT);
                oldBr = (HBRUSH)SelectObject(cd->hdc, hFill);
                RoundRect(cd->hdc, ch.left, top, thumbCx + 1, bot + 1, rad, rad);
                SelectObject(cd->hdc, oldBr);
                DeleteObject(hFill);
            }

            SelectObject(cd->hdc, oldPen);
            return CDRF_SKIPDEFAULT;
        }
        if (cd->dwItemSpec == TBCD_THUMB) {
            RECT tr = cd->rc;
            int cx = (tr.left + tr.right) / 2;
            int cy = (tr.top + tr.bottom) / 2;
            int outerR = ScaleDpi(9, dpi);
            int innerR = ScaleDpi(g_app.draggingSlider ? 6 : 5, dpi);

            /* Outer dark circular ring */
            HBRUSH hOuter = CreateSolidBrush(CLR_THUMB_RING);
            HPEN hOuterPen = CreatePen(PS_SOLID, 1, RGB(96, 96, 104));
            HBRUSH oldBr = (HBRUSH)SelectObject(cd->hdc, hOuter);
            HPEN oldPen  = (HPEN)SelectObject(cd->hdc, hOuterPen);
            Ellipse(cd->hdc, cx - outerR, cy - outerR, cx + outerR + 1, cy + outerR + 1);
            SelectObject(cd->hdc, oldBr);
            SelectObject(cd->hdc, oldPen);
            DeleteObject(hOuter);
            DeleteObject(hOuterPen);

            /* Inner accent core */
            COLORREF dotClr = g_app.devAvailable ? CLR_ACCENT : CLR_TEXT_MUTED;
            HBRUSH hInner = CreateSolidBrush(dotClr);
            HPEN hInnerPen = CreatePen(PS_SOLID, 1, dotClr);
            oldBr  = (HBRUSH)SelectObject(cd->hdc, hInner);
            oldPen = (HPEN)SelectObject(cd->hdc, hInnerPen);
            Ellipse(cd->hdc, cx - innerR, cy - innerR, cx + innerR + 1, cy + innerR + 1);
            SelectObject(cd->hdc, oldBr);
            SelectObject(cd->hdc, oldPen);
            DeleteObject(hInner);
            DeleteObject(hInnerPen);
            return CDRF_SKIPDEFAULT;
        }
        break;

    default:
        break;
    }
    return CDRF_DODEFAULT;
}

/* ==========================================================================
 * Popup Flyout Layout, Painting & Lifecycle
 * ========================================================================== */

static void LayoutFlyoutControls(UINT dpi)
{
    if (!g_app.hwndFlyout) {
        return;
    }

    int padX     = ScaleDpi(18, dpi);
    int flyoutW  = ScaleDpi(324, dpi);
    int sliderY  = ScaleDpi(48, dpi);
    int sliderH  = ScaleDpi(30, dpi);
    int iconPad  = ScaleDpi(26, dpi);
    int btnY     = ScaleDpi(92, dpi);
    int btnH     = ScaleDpi(30, dpi);
    int btnGap   = ScaleDpi(8, dpi);
    int btnW     = (flyoutW - padX * 2 - btnGap * 2) / 3;
    int autoY    = ScaleDpi(134, dpi);
    int autoH    = ScaleDpi(28, dpi);

    MoveWindow(g_app.hwndSlider,
               padX + iconPad, sliderY,
               flyoutW - (padX + iconPad) * 2, sliderH, TRUE);
    MoveWindow(g_app.hwndBtnOff,
               padX, btnY, btnW, btnH, TRUE);
    MoveWindow(g_app.hwndBtn50,
               padX + btnW + btnGap, btnY, btnW, btnH, TRUE);
    MoveWindow(g_app.hwndBtn100,
               padX + (btnW + btnGap) * 2, btnY,
               flyoutW - padX - (padX + (btnW + btnGap) * 2), btnH, TRUE);
    MoveWindow(g_app.hwndChkAuto,
               padX, autoY, flyoutW - padX * 2, autoH, TRUE);
}

static void SyncFlyoutControls(void)
{
    if (!g_app.hwndFlyout) {
        return;
    }

    BOOL canWrite = g_app.devAvailable && !g_app.readOnly;
    if (g_app.hwndSlider) {
        EnableWindow(g_app.hwndSlider, canWrite);
        if (!g_app.draggingSlider) {
            SendMessageW(g_app.hwndSlider, TBM_SETPOS, TRUE, (LPARAM)g_app.level);
        }
        InvalidateRect(g_app.hwndSlider, NULL, FALSE);
    }
    if (g_app.hwndBtnOff)  { EnableWindow(g_app.hwndBtnOff, canWrite);  InvalidateRect(g_app.hwndBtnOff, NULL, FALSE); }
    if (g_app.hwndBtn50)   { EnableWindow(g_app.hwndBtn50, canWrite);   InvalidateRect(g_app.hwndBtn50, NULL, FALSE); }
    if (g_app.hwndBtn100)  { EnableWindow(g_app.hwndBtn100, canWrite);  InvalidateRect(g_app.hwndBtn100, NULL, FALSE); }
    if (g_app.hwndChkAuto) { EnableWindow(g_app.hwndChkAuto, canWrite); InvalidateRect(g_app.hwndChkAuto, NULL, FALSE); }

    if (IsWindowVisible(g_app.hwndFlyout)) {
        InvalidateRect(g_app.hwndFlyout, NULL, FALSE);
    }
}

static void ShowFlyoutNearCursor(void)
{
    if (!g_app.hwndFlyout) {
        return;
    }

    /* Refresh live hardware state right before displaying */
    APPLE_POWER_BACKLIGHT_STATE st;
    DWORD err = ERROR_SUCCESS;
    if (QueryBacklightState(&st, &err)) {
        g_app.devAvailable       = TRUE;
        g_app.lastError          = ERROR_SUCCESS;
        g_app.level              = st.Level;
        g_app.recommendedAutoLvl = st.RecommendedAutoLvl;
        g_app.flags              = st.Flags;
        g_app.haveInitialPoll    = TRUE;
    } else {
        g_app.devAvailable       = FALSE;
        g_app.lastError          = err;
        g_app.lastReconnectTryMs = GetTickCount64();
    }
    UpdateTrayIconAndTooltip(FALSE);

    POINT pt;
    GetCursorPos(&pt);
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        mi.rcWork.left   = 0;
        mi.rcWork.top    = 0;
        mi.rcWork.right  = GetSystemMetrics(SM_CXSCREEN);
        mi.rcWork.bottom = GetSystemMetrics(SM_CYSCREEN) - 48;
    }

    /* Measure DPI of the target monitor where the flyout will appear */
    UINT dpi = GetMonitorDpiSafe(hMon, g_app.hwndFlyout);
    if (dpi != g_app.flyoutDpi) {
        g_app.flyoutDpi = dpi;
        RebuildFonts(dpi);
        LayoutFlyoutControls(dpi);
    }

    int flyoutW = ScaleDpi(324, dpi);
    int flyoutH = ScaleDpi(200, dpi);
    int margin  = ScaleDpi(12, dpi);

    /* Anchor above the taskbar centered horizontally on cursor, clamped to work area */
    int x = pt.x - flyoutW / 2;
    int y = mi.rcWork.bottom - flyoutH - margin;

    if (pt.y < (mi.rcWork.top + mi.rcWork.bottom) / 2) {
        /* Top taskbar edge case */
        y = mi.rcWork.top + margin;
    }
    if (x + flyoutW > mi.rcWork.right - margin) {
        x = mi.rcWork.right - flyoutW - margin;
    }
    if (x < mi.rcWork.left + margin) {
        x = mi.rcWork.left + margin;
    }
    if (y < mi.rcWork.top + margin) {
        y = mi.rcWork.top + margin;
    }

    SyncFlyoutControls();

    SetWindowPos(g_app.hwndFlyout, HWND_TOPMOST, x, y, flyoutW, flyoutH, SWP_SHOWWINDOW);
    SetForegroundWindow(g_app.hwndFlyout);
    if (g_app.hwndSlider && IsWindowEnabled(g_app.hwndSlider)) {
        SetFocus(g_app.hwndSlider);
    } else {
        SetFocus(g_app.hwndFlyout);
    }
    InvalidateRect(g_app.hwndFlyout, NULL, FALSE);
}

static void HideFlyout(void)
{
    if (!g_app.hwndFlyout || !IsWindowVisible(g_app.hwndFlyout)) {
        return;
    }
    FlushPendingSliderWrite(TRUE);
    g_app.draggingSlider   = FALSE;
    g_app.hoverCtrlId      = 0;
    g_app.lastFlyoutHideMs = GetTickCount64();
    ShowWindow(g_app.hwndFlyout, SW_HIDE);
}

static void PaintFlyoutWindow(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP oldBmp = (HBITMAP)SelectObject(memDc, memBmp);

    UINT dpi = g_app.flyoutDpi ? g_app.flyoutDpi : 96u;
    int padX = ScaleDpi(18, dpi);
    int padY = ScaleDpi(14, dpi);

    /* Fill dark background & subtle border */
    FillRect(memDc, &rc, g_app.hBrBg);

    HPEN hBorder = CreatePen(PS_SOLID, 1, CLR_BORDER);
    HBRUSH hNull = (HBRUSH)GetStockObject(NULL_BRUSH);
    HPEN oldPen  = (HPEN)SelectObject(memDc, hBorder);
    HBRUSH oldBr = (HBRUSH)SelectObject(memDc, hNull);
    Rectangle(memDc, 0, 0, w, h);
    SelectObject(memDc, oldBr);
    SelectObject(memDc, oldPen);
    DeleteObject(hBorder);

    SetBkMode(memDc, TRANSPARENT);

    /* Header title */
    HFONT oldFont = (HFONT)SelectObject(memDc, g_app.hFontTitle);
    SetTextColor(memDc, CLR_TEXT_PRIMARY);
    RECT rcTitle = { padX, padY, w - padX - ScaleDpi(60, dpi), padY + ScaleDpi(24, dpi) };
    DrawTextW(memDc, L"Keyboard Backlight", -1, &rcTitle,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    /* Live percentage readout */
    wchar_t pctBuf[24];
    if (g_app.devAvailable) {
        swprintf(pctBuf, 24, L"%u%%", (unsigned)LevelToPct(g_app.level));
    } else {
        swprintf(pctBuf, 24, L"--");
    }
    SelectObject(memDc, g_app.hFontPct);
    SetTextColor(memDc, (g_app.devAvailable && g_app.level > 0u) ? CLR_ACCENT : CLR_TEXT_MUTED);
    RECT rcPct = { w - padX - ScaleDpi(64, dpi), padY, w - padX, padY + ScaleDpi(24, dpi) };
    DrawTextW(memDc, pctBuf, -1, &rcPct, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    /* Dim (left) & Bright (right) backlight glyphs flanking the slider */
    int glyphCy = ScaleDpi(48 + 15, dpi);
    DrawBacklightGlyphGdi(memDc, padX + ScaleDpi(9, dpi), glyphCy,
                          ScaleDpi(7, dpi), CLR_TEXT_MUTED, FALSE);
    DrawBacklightGlyphGdi(memDc, w - padX - ScaleDpi(10, dpi), glyphCy,
                          ScaleDpi(8, dpi),
                          g_app.devAvailable ? CLR_TEXT_PRIMARY : CLR_TEXT_MUTED, TRUE);

    /* Bottom status / hotkey hint */
    SelectObject(memDc, g_app.hFontSmall);
    RECT rcHint = { padX, h - ScaleDpi(28, dpi), w - padX, h - ScaleDpi(10, dpi) };
    if (!g_app.devAvailable) {
        SetTextColor(memDc, CLR_TEXT_WARN);
        DrawTextW(memDc, L"ApplePowerSMC unavailable — check ApplePower driver",
                  -1, &rcHint, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else if (g_app.readOnly) {
        SetTextColor(memDc, CLR_TEXT_WARN);
        DrawTextW(memDc, L"Read-only — run as Administrator to adjust level",
                  -1, &rcHint, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else {
        SetTextColor(memDc, CLR_TEXT_MUTED);
        DrawTextW(memDc, L"Hotkeys: F5 / F6 (Fn+Esc switches Fn mode)",
                  -1, &rcHint, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    SelectObject(memDc, oldFont);

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK FlyoutWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        g_app.flyoutDpi = GetWindowDpiSafe(hwnd);
        RebuildFonts(g_app.flyoutDpi);

        g_app.hwndSlider = CreateWindowExW(
            0, TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
            0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)IDC_SLIDER, g_app.hInst, NULL);
        SendMessageW(g_app.hwndSlider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 255));
        SendMessageW(g_app.hwndSlider, TBM_SETPAGESIZE, 0, 26);
        SendMessageW(g_app.hwndSlider, TBM_SETLINESIZE, 0, 13);

        g_app.hwndBtnOff = CreateWindowExW(
            0, L"BUTTON", L"Off (0%)",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)IDC_BTN_OFF, g_app.hInst, NULL);
        g_app.hwndBtn50 = CreateWindowExW(
            0, L"BUTTON", L"50%",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)IDC_BTN_50, g_app.hInst, NULL);
        g_app.hwndBtn100 = CreateWindowExW(
            0, L"BUTTON", L"100%",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)IDC_BTN_100, g_app.hInst, NULL);
        g_app.hwndChkAuto = CreateWindowExW(
            0, L"BUTTON", L"Auto (ALS)",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)IDC_CHK_AUTO, g_app.hInst, NULL);

        AttachFlatBtnHover(g_app.hwndBtnOff);
        AttachFlatBtnHover(g_app.hwndBtn50);
        AttachFlatBtnHover(g_app.hwndBtn100);
        AttachFlatBtnHover(g_app.hwndChkAuto);

        LayoutFlyoutControls(g_app.flyoutDpi);
        ApplyWin11DarkRoundedFrame(hwnd);
        return 0;
    }

    case WM_PAINT:
        PaintFlyoutWindow(hwnd);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        SetBkColor(hdc, CLR_BG);
        SetTextColor(hdc, CLR_TEXT_PRIMARY);
        return (LRESULT)g_app.hBrBg;
    }

    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT *dis = (const DRAWITEMSTRUCT *)lParam;
        if (dis && dis->CtlType == ODT_BUTTON) {
            if (dis->CtlID == IDC_CHK_AUTO) {
                DrawOwnerAutoToggle(dis);
            } else {
                DrawOwnerPresetButton(dis);
            }
            return TRUE;
        }
        break;
    }

    case WM_NOTIFY: {
        const NMHDR *hdr = (const NMHDR *)lParam;
        if (hdr && hdr->idFrom == IDC_SLIDER && hdr->code == NM_CUSTOMDRAW) {
            return HandleSliderCustomDraw((LPNMCUSTOMDRAW)lParam);
        }
        break;
    }

    case WM_HSCROLL:
        if ((HWND)lParam == g_app.hwndSlider) {
            UINT code = LOWORD(wParam);
            LRESULT pos = SendMessageW(g_app.hwndSlider, TBM_GETPOS, 0, 0);
            if (pos < 0) pos = 0;
            if (pos > 255) pos = 255;

            if (code == TB_THUMBTRACK) {
                g_app.draggingSlider     = TRUE;
                g_app.level              = (uint32_t)pos;
                g_app.pendingSliderLevel = (uint32_t)pos;
                g_app.sliderDirty        = TRUE;
                InvalidateRect(hwnd, NULL, FALSE);
                FlushPendingSliderWrite(FALSE);
            } else if (code == TB_ENDTRACK) {
                g_app.draggingSlider = FALSE;
                g_app.level          = (uint32_t)pos;
                if (g_app.sliderDirty || g_app.pendingSliderLevel != (uint32_t)pos) {
                    g_app.pendingSliderLevel = (uint32_t)pos;
                    g_app.sliderDirty        = TRUE;
                }
                FlushPendingSliderWrite(TRUE);
                InvalidateRect(g_app.hwndSlider, NULL, FALSE);
            } else {
                /* TB_THUMBPOSITION, TB_LINEUP, TB_LINEDOWN, TB_PAGEUP, TB_PAGEDOWN, TB_TOP, TB_BOTTOM */
                g_app.level              = (uint32_t)pos;
                g_app.pendingSliderLevel = (uint32_t)pos;
                g_app.sliderDirty        = TRUE;
                InvalidateRect(hwnd, NULL, FALSE);
                FlushPendingSliderWrite(code == TB_THUMBPOSITION);
            }
            return 0;
        }
        break;

    case WM_TIMER:
        if (wParam == TIMER_SLIDER_FLUSH) {
            FlushPendingSliderWrite(TRUE);
            return 0;
        }
        break;

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        switch (id) {
        case IDC_BTN_OFF:
            ApplyManualLevel(0u, 120u, TRUE);
            return 0;
        case IDC_BTN_50:
            ApplyManualLevel(PctToLevel(50u), 120u, TRUE);
            return 0;
        case IDC_BTN_100:
            ApplyManualLevel(255u, 120u, TRUE);
            return 0;
        case IDC_CHK_AUTO:
            ToggleAutoAls();
            return 0;
        default:
            break;
        }
        break;
    }

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            HideFlyout();
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            HideFlyout();
            return 0;
        }
        break;

    case WM_CLOSE:
        HideFlyout();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ==========================================================================
 * Tray Right-Click Context Menu
 * ========================================================================== */

static void ShowTrayContextMenu(void)
{
    /* Refresh status for accurate checkmark */
    APPLE_POWER_BACKLIGHT_STATE st;
    if (QueryBacklightState(&st, NULL)) {
        g_app.devAvailable       = TRUE;
        g_app.level              = st.Level;
        g_app.recommendedAutoLvl = st.RecommendedAutoLvl;
        g_app.flags              = st.Flags;
    }

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    BOOL canWrite = g_app.devAvailable && !g_app.readOnly;
    UINT disFlag  = canWrite ? 0u : MF_GRAYED;
    UINT autoChk  = (g_app.devAvailable &&
                     (g_app.flags & APPLE_POWER_BL_FLAG_AUTO_ENABLED) != 0u)
                        ? MF_CHECKED
                        : MF_UNCHECKED;
    uint32_t pct  = LevelToPct(g_app.level);

    AppendMenuW(hMenu, MF_STRING, IDM_OPEN, L"Open Controls");
    SetMenuDefaultItem(hMenu, IDM_OPEN, FALSE);
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING | autoChk | disFlag, IDM_AUTO_ALS, L"Auto Brightness (ALS)");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING | disFlag | ((g_app.devAvailable && pct == 0u)   ? MF_CHECKED : 0u),
                IDM_PRESET_OFF, L"Off (0%)");
    AppendMenuW(hMenu, MF_STRING | disFlag | ((g_app.devAvailable && pct == 50u)  ? MF_CHECKED : 0u),
                IDM_PRESET_50, L"50%");
    AppendMenuW(hMenu, MF_STRING | disFlag | ((g_app.devAvailable && pct == 100u) ? MF_CHECKED : 0u),
                IDM_PRESET_100, L"100%");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_app.hwndMain);
    TrackPopupMenuEx(hMenu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON,
                     pt.x, pt.y, g_app.hwndMain, NULL);
    PostMessageW(g_app.hwndMain, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

/* ==========================================================================
 * Hidden Main Window (Tray Events, Polling Timer & TaskbarCreated Recovery)
 * ========================================================================== */

static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg != 0u && msg == g_app.wmTaskbarCreated) {
        g_app.trayAdded = FALSE;
        UpdateTrayIconAndTooltip(TRUE);
        return 0;
    }

    switch (msg) {
    case WM_APP_TRAY: {
        UINT ev = LOWORD(lParam);
        if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
            if (g_app.hwndFlyout && IsWindowVisible(g_app.hwndFlyout)) {
                HideFlyout();
            } else if ((GetTickCount64() - g_app.lastFlyoutHideMs) > 220u) {
                ShowFlyoutNearCursor();
            }
            return 0;
        }
        if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            HideFlyout();
            ShowTrayContextMenu();
            return 0;
        }
        return 0;
    }

    case WM_APP_SHOW_FLYOUT:
        ShowFlyoutNearCursor();
        return 0;

    case WM_APP_QUIT:
        DestroyWindow(hwnd);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_OPEN:
            ShowFlyoutNearCursor();
            return 0;
        case IDM_AUTO_ALS:
            ToggleAutoAls();
            return 0;
        case IDM_PRESET_OFF:
            ApplyManualLevel(0u, 120u, TRUE);
            return 0;
        case IDM_PRESET_50:
            ApplyManualLevel(PctToLevel(50u), 120u, TRUE);
            return 0;
        case IDM_PRESET_100:
            ApplyManualLevel(255u, 120u, TRUE);
            return 0;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
        }
        break;

    case WM_TIMER:
        if (wParam == TIMER_POLL_BACKLIGHT) {
            PollBacklightTimerTick();
            return 0;
        }
        break;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_POLL_BACKLIGHT);
        RemoveTrayIcon();
        if (g_app.hwndFlyout) {
            DestroyWindow(g_app.hwndFlyout);
            g_app.hwndFlyout = NULL;
        }
        if (g_app.hwndOsd) {
            DestroyWindow(g_app.hwndOsd);
            g_app.hwndOsd = NULL;
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ==========================================================================
 * Entry Point
 * ========================================================================== */

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    LPWSTR lpCmdLine, int nCmdShow)
{
    (void)hPrevInstance;
    (void)nCmdShow;

    memset(&g_app, 0, sizeof(g_app));
    g_app.hInst          = hInstance;
    g_app.trayIconBucket = -99;

    /* Support --quit to cleanly stop a running tray instance */
    if (lpCmdLine && wcsstr(lpCmdLine, L"--quit") != NULL) {
        HWND hExisting = FindWindowW(ASI_MAIN_WND_CLASS, NULL);
        if (hExisting) {
            PostMessageW(hExisting, WM_APP_QUIT, 0, 0);
        }
        return 0;
    }

    /* Single-instance guard */
    g_app.hMutex = CreateMutexW(NULL, TRUE, ASI_MUTEX_NAME);
    if (!g_app.hMutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND hExisting = FindWindowW(ASI_MAIN_WND_CLASS, NULL);
        if (hExisting) {
            PostMessageW(hExisting, WM_APP_SHOW_FLYOUT, 0, 0);
        }
        CloseHandle(g_app.hMutex);
        return 0;
    }

    InitDynamicApis();

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    g_app.hBrBg            = CreateSolidBrush(CLR_BG);
    g_app.wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    /* Register window classes */
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.lpfnWndProc   = MainWndProc;
    wc.lpszClassName = ASI_MAIN_WND_CLASS;
    if (!RegisterClassExW(&wc)) {
        goto cleanup;
    }

    wc.lpfnWndProc   = FlyoutWndProc;
    wc.lpszClassName = ASI_FLYOUT_WND_CLASS;
    wc.hbrBackground = g_app.hBrBg;
    if (!RegisterClassExW(&wc)) {
        goto cleanup;
    }

    wc.lpfnWndProc   = OsdWndProc;
    wc.lpszClassName = ASI_OSD_WND_CLASS;
    wc.hbrBackground = NULL;
    if (!RegisterClassExW(&wc)) {
        goto cleanup;
    }

    /* Create hidden top-level main window (receives TaskbarCreated & tray callbacks) */
    g_app.hwndMain = CreateWindowExW(
        0, ASI_MAIN_WND_CLASS, L"AsiKbdBacklight",
        WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, hInstance, NULL);
    if (!g_app.hwndMain) {
        goto cleanup;
    }

    /* Create dark borderless popup flyout (initially hidden) */
    g_app.hwndFlyout = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        ASI_FLYOUT_WND_CLASS, L"Keyboard Backlight",
        WS_POPUP | WS_CLIPCHILDREN,
        0, 0, 324, 200,
        g_app.hwndMain, NULL, hInstance, NULL);
    if (!g_app.hwndFlyout) {
        goto cleanup;
    }

    /* Create translucent non-activating OSD window (initially hidden) */
    g_app.hwndOsd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        ASI_OSD_WND_CLASS, L"",
        WS_POPUP,
        0, 0, 272, 78,
        NULL, NULL, hInstance, NULL);
    if (g_app.hwndOsd) {
        ApplyWin11DarkRoundedFrame(g_app.hwndOsd);
        SetLayeredWindowAttributes(g_app.hwndOsd, 0, OSD_ALPHA_MAX, LWA_ALPHA);
    }

    /* Initial hardware query + tray icon registration */
    PollBacklightTimerTick();
    UpdateTrayIconAndTooltip(TRUE);

    /* Lightweight 150 ms OSD/external-change poll timer */
    SetTimer(g_app.hwndMain, TIMER_POLL_BACKLIGHT, POLL_INTERVAL_MS, NULL);

    /* Message loop with clean Esc-to-close flyout regardless of child focus */
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE &&
            g_app.hwndFlyout && IsWindowVisible(g_app.hwndFlyout) &&
            (msg.hwnd == g_app.hwndFlyout || IsChild(g_app.hwndFlyout, msg.hwnd))) {
            HideFlyout();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

cleanup:
    RemoveTrayIcon();
    if (g_app.hTrayIcon)  DestroyIcon(g_app.hTrayIcon);
    if (g_app.hFontTitle) DeleteObject(g_app.hFontTitle);
    if (g_app.hFontPct)   DeleteObject(g_app.hFontPct);
    if (g_app.hFontBody)  DeleteObject(g_app.hFontBody);
    if (g_app.hFontSmall) DeleteObject(g_app.hFontSmall);
    if (g_app.hBrBg)      DeleteObject(g_app.hBrBg);
    if (g_app.hMutex)     CloseHandle(g_app.hMutex);
    return 0;
}

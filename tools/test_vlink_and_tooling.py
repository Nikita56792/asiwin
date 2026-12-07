#!/usr/bin/env python3
"""Unit tests for VLink framing/CLI, AsiWinAgent.c contracts, incremental WDK builder, 4-entry BCD, and dev_driver_cycle."""
from __future__ import annotations

import json
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from typing import Any

import pytest

TOOLS_DIR = Path(__file__).resolve().parent
WDK_DIR = TOOLS_DIR / "wdk_build"
for p in (TOOLS_DIR, WDK_DIR):
    if str(p) not in sys.path:
        sys.path.insert(0, str(p))

import asiwin_win_ctl as ctl  # noqa: E402
import build_wdk_parallels as wdk  # noqa: E402
import dev_driver_cycle as cycle  # noqa: E402
import lint_winpe_cmd  # noqa: E402


# ============================================================================
# 1. AsiWinAgent.c Static Contract + CRC-32 Parity Tests
# ============================================================================


class TestAsiWinAgentContract:
    AGENT_C = TOOLS_DIR / "win_agent" / "AsiWinAgent.c"

    def test_exact_ioctls_and_service_contracts_present(self) -> None:
        src = self.AGENT_C.read_text(encoding="utf-8")
        assert 'L"\\\\\\\\.\\\\AsiWinLink"' in src
        assert "CTL_CODE(FILE_DEVICE_UNKNOWN, 0x880, METHOD_BUFFERED, FILE_ANY_ACCESS)" in src
        assert "CTL_CODE(FILE_DEVICE_UNKNOWN, 0x881, METHOD_BUFFERED, FILE_ANY_ACCESS)" in src
        assert "CTL_CODE(FILE_DEVICE_UNKNOWN, 0x882, METHOD_BUFFERED, FILE_ANY_ACCESS)" in src
        assert "0x4B4E4C56u" in src
        for tok in (
            "VLINK_CMD_PING",
            "VLINK_CMD_EXEC",
            "VLINK_CMD_UPLOAD",
            "VLINK_CMD_DOWNLOAD",
            "VLINK_CMD_REBOOT",
            "--install-service",
            "SafeBoot\\\\Minimal\\\\AsiWinAgent",
            "SafeBoot\\\\Network\\\\AsiWinAgent",
            "InitiateSystemShutdownExW",
            "ExitWindowsEx",
            "cmd.exe /c",
        ):
            assert tok in src, f"Missing expected contract token in AsiWinAgent.c: {tok}"

    def test_c_crc32_matches_python_zlib_crc32(self, tmp_path: Path) -> None:
        """Verify AsiWinAgent.c's exact IEEE 802.3 CRC-32 algorithm matches Python zlib.crc32 bit-for-bit."""
        src = self.AGENT_C.read_text(encoding="utf-8")
        assert "0xEDB88320u" in src
        harness = tmp_path / "crc_check.c"
        exe = tmp_path / "crc_check"
        harness.write_text(
            """
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint32_t tbl[256];
static void init(void) {
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t c = i;
        for (uint32_t j = 0; j < 8u; j++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        tbl[i] = c;
    }
}
static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++)
        crc = tbl[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}
int main(void) {
    init();
    const char *s = "123456789";
    printf("%08x\\n", crc32_update(0u, (const uint8_t *)s, strlen(s)));
    uint8_t hdr[16] = {'V','L','N','K', 1,0,0,0, 7,0,0,0, 4,0,0,0};
    uint8_t pay[4]  = {'t','e','s','t'};
    uint32_t c = crc32_update(0u, hdr, 16);
    c = crc32_update(c, pay, 4);
    printf("%08x\\n", c);
    return 0;
}
""",
            encoding="utf-8",
        )
        subprocess.run(["clang", "-O2", str(harness), "-o", str(exe)], check=True)
        out = subprocess.check_output([str(exe)], text=True).strip().splitlines()
        assert int(out[0], 16) == (zlib.crc32(b"123456789") & 0xFFFFFFFF) == 0xCBF43926
        assert int(out[1], 16) == ctl.compute_frame_crc(ctl.VLINK_MAGIC, 1, 7, b"test")

    def test_usb_hotplug_ioctls_cli_and_dynamic_cfgmgr32_contract(self) -> None:
        src = self.AGENT_C.read_text(encoding="utf-8")
        assert '#define ASIWIN_AGENT_VERSION        "1.1.1"' in src
        assert (
            "#define IOCTL_ASIWIN_USB_HOTPLUG_STATE "
            "CTL_CODE(FILE_DEVICE_UNKNOWN, 0x883, METHOD_BUFFERED, FILE_ANY_ACCESS)"
        ) in src
        assert (
            "#define IOCTL_ASIWIN_USB_RECYCLE       "
            "CTL_CODE(FILE_DEVICE_UNKNOWN, 0x884, METHOD_BUFFERED, FILE_ANY_ACCESS)"
        ) in src
        assert "#define ASIWIN_USB_MAX_PORTS           2u" in src

        # Must use MSVC-safe C_ASSERT and never bare _Static_assert
        assert "_Static_assert" not in src
        for check in (
            "C_ASSERT(sizeof(ASIWIN_USB_PORT_STATE) == 64);",
            "C_ASSERT(sizeof(ASIWIN_USB_HOTPLUG_INFO) == 144);",
            "C_ASSERT(sizeof(ASIWIN_USB_RECYCLE_REQ) == 8);",
            "C_ASSERT(sizeof(ASIWIN_USB_RECYCLE_RESP) == 24);",
        ):
            assert check in src, f"Missing compile-time ABI assertion: {check}"

        # Exact EL2 status bit masks
        for tok in (
            "ASIWIN_EL2_USB_HANDED_OFF",
            "(1ULL << 0)",
            "ASIWIN_EL2_USB_SKIPPED",
            "(1ULL << 1)",
            "ASIWIN_EL2_USB_HALTED",
            "(1ULL << 2)",
            "ASIWIN_EL2_USB_RUNNING",
            "(1ULL << 3)",
            "ASIWIN_EL2_USB_STANDALONE",
            "(1ULL << 4)",
        ):
            assert tok in src, f"Missing EL2 USB status bit mask token: {tok}"

        # Dynamic cfgmgr32.dll loading with zero static link-library hazard
        assert "#include <cfgmgr32.h>" not in src
        assert "pragma comment" not in src
        assert 'LoadLibraryW(L"cfgmgr32.dll")' in src
        for sym in (
            '"CM_Locate_DevNodeW"',
            '"CM_Get_Parent"',
            '"CM_Query_And_Remove_SubTreeW"',
            '"CM_Setup_DevNode"',
            '"CM_Disable_DevNode"',
            '"CM_Enable_DevNode"',
            '"CM_Get_DevNode_Status"',
            '"CM_Get_Device_ID_List_SizeW"',
            '"CM_Get_Device_ID_ListW"',
            '"CM_Reenumerate_DevNode"',
        ):
            assert sym in src, f"Missing dynamic cfgmgr32 GetProcAddress export: {sym}"

        for const in (
            "#define CM_REMOVE_NO_RESTART           0x00000002u",
            "#define CM_SETUP_DEVNODE_READY         0x00000000u",
            "#define CM_REENUMERATE_SYNCHRONOUS     0x00000001u",
        ):
            assert const in src, f"Missing cfgmgr32 constant: {const}"

        # CLI flags & independent background monitor thread
        for tok in (
            'L"--usb-status"',
            'L"--recycle-usb"',
            "AsiWinAgent.exe --usb-status",
            "AsiWinAgent.exe --recycle-usb <0|1>",
            "UsbHotplugMonitorThread",
            "FILE_SHARE_READ | FILE_SHARE_WRITE",
            "WaitForSingleObject(g_stop_event, 250)",
            "WaitForSingleObject(g_stop_event, 2000)",
            "last_handled_gen",
            "find_xhci_devnode",
            "recycle_usb_port",
        ):
            assert tok in src, f"Missing USB hot-plug agent contract token: {tok}"

        # Both svc_main and run_console_mode must start & stop the independent USB monitor
        assert "start_usb_hotplug_monitor(void)" in src
        assert src.count("start_usb_hotplug_monitor()") == 2  # svc_main + run_console_mode
        assert src.count("stop_usb_hotplug_monitor(") >= 3   # definition + svc_main + run_console_mode

    def test_usb_hotplug_abi_struct_sizes_and_offsets(self, tmp_path: Path) -> None:
        """Compile AsiWinAgent.c's exact packed USB ABI structs with clang and verify sizes & field offsets."""
        src = self.AGENT_C.read_text(encoding="utf-8")
        m_pack = re.search(r"(#pragma pack\(push, 1\).*?#pragma pack\(pop\))", src, re.S)
        assert m_pack is not None, "Could not locate #pragma pack(push, 1) ABI block in AsiWinAgent.c"

        harness = tmp_path / "usb_abi_check.c"
        exe = tmp_path / "usb_abi_check"
        harness.write_text(
            f"""
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define FILE_DEVICE_UNKNOWN 0x00000022u
#define METHOD_BUFFERED     0u
#define FILE_ANY_ACCESS     0u
#define CTL_CODE(dt, fn, m, a) (((dt) << 16) | ((a) << 14) | ((fn) << 2) | (m))
#define ASIWIN_USB_MAX_PORTS 2u
#define IOCTL_ASIWIN_USB_HOTPLUG_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x883u, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ASIWIN_USB_RECYCLE       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x884u, METHOD_BUFFERED, FILE_ANY_ACCESS)

{m_pack.group(1)}

int main(void) {{
    printf("%zu %zu %zu %zu\\n",
           sizeof(ASIWIN_USB_PORT_STATE),
           sizeof(ASIWIN_USB_HOTPLUG_INFO),
           sizeof(ASIWIN_USB_RECYCLE_REQ),
           sizeof(ASIWIN_USB_RECYCLE_RESP));
    printf("%zu %zu %zu %zu %zu %zu %zu %zu\\n",
           offsetof(ASIWIN_USB_PORT_STATE, port_idx),
           offsetof(ASIWIN_USB_PORT_STATE, i2c_addr),
           offsetof(ASIWIN_USB_PORT_STATE, recycle_pending),
           offsetof(ASIWIN_USB_PORT_STATE, mode_fourcc),
           offsetof(ASIWIN_USB_PORT_STATE, connect_gen),
           offsetof(ASIWIN_USB_PORT_STATE, el2_status),
           offsetof(ASIWIN_USB_PORT_STATE, last_change_tick_ms),
           offsetof(ASIWIN_USB_PORT_STATE, reserved1));
    printf("%zu %zu %zu %zu %zu\\n",
           offsetof(ASIWIN_USB_HOTPLUG_INFO, ports),
           offsetof(ASIWIN_USB_RECYCLE_REQ, flags),
           offsetof(ASIWIN_USB_RECYCLE_RESP, el2_status_after),
           offsetof(ASIWIN_USB_RECYCLE_RESP, recycle_ok_count),
           offsetof(ASIWIN_USB_RECYCLE_RESP, reserved));
    printf("0x%08x 0x%08x\\n",
           (unsigned)IOCTL_ASIWIN_USB_HOTPLUG_STATE,
           (unsigned)IOCTL_ASIWIN_USB_RECYCLE);
    return 0;
}}
""",
            encoding="utf-8",
        )
        subprocess.run(["clang", "-O2", "-Wall", "-Wextra", "-Werror", str(harness), "-o", str(exe)], check=True)
        lines = subprocess.check_output([str(exe)], text=True).strip().splitlines()
        assert lines[0] == "64 144 8 24"
        assert lines[1] == "0 4 10 12 24 40 48 56"
        assert lines[2] == "16 4 8 16 20"
        assert lines[3] == "0x0022220c 0x00222210"

    def test_usb_recycle_fail_closed_and_always_reenable_source_invariants(self) -> None:
        """Verify structural safety invariants inside recycle_usb_port() (v1.1.1 live M2 sequence)."""
        src = self.AGENT_C.read_text(encoding="utf-8")
        m_fn = re.search(
            r"static int recycle_usb_port\(HANDLE hLink, uint32_t port_idx\)\n\{(.*?)\n\}\n",
            src,
            re.S,
        )
        assert m_fn is not None, "Could not locate recycle_usb_port() in AsiWinAgent.c"
        body = m_fn.group(1)

        idx_unsupported = body.index("el2_st == ~0ULL")
        idx_skipped = body.index("ASIWIN_EL2_USB_SKIPPED")
        idx_handed_off = body.index("ASIWIN_EL2_USB_HANDED_OFF")
        idx_parent = body.index("g_cm.GetParent(&parent_inst, dev_inst, 0)")
        idx_qrem = body.index("g_cm.QueryAndRemoveSubTreeW(")
        idx_ioctl = body.index("usb_ioctl_recycle(")
        idx_restart_lbl = body.index("restart:")
        idx_setup = body.index("g_cm.SetupDevNode(dev_inst, CM_SETUP_DEVNODE_READY)")

        # Fail-closed pre-flight guards must ALL precede QueryAndRemoveSubTreeW
        assert idx_unsupported < idx_qrem
        assert idx_skipped < idx_qrem
        assert idx_handed_off < idx_qrem
        assert idx_parent < idx_qrem
        # Quiesce -> EL2 recycle -> ALWAYS restart order
        assert idx_qrem < idx_ioctl < idx_restart_lbl < idx_setup

        # ZERO early return statements allowed between QueryAndRemoveSubTreeW and restart:
        between_stop_and_restart = body[idx_qrem:idx_restart_lbl]
        assert re.search(r"\breturn\b", between_stop_and_restart) is None, (
            "Found early return between CM_Query_And_Remove_SubTreeW and restart: — XHC1 could be left stopped!"
        )
        # Retry once after 150 ms on SetupDevNode failure / prob != 0, plus Enable + parent Reenumerate fallback
        after_restart = body[idx_restart_lbl:]
        assert "Sleep(150)" in after_restart
        assert after_restart.count("g_cm.SetupDevNode(dev_inst, CM_SETUP_DEVNODE_READY)") >= 2
        assert "g_cm.EnableDevNode(dev_inst, 0)" in after_restart
        assert "g_cm.ReenumerateDevNode(parent_inst, CM_REENUMERATE_SYNCHRONOUS)" in after_restart
        assert "find_xhci_devnode(" in after_restart

    def test_usb_recycle_and_devnode_behavior_in_clang_mock_harness(self, tmp_path: Path) -> None:
        """Compile the real USB hot-plug coordination C code from AsiWinAgent.c with a Win32 mock and test all branches."""
        src = self.AGENT_C.read_text(encoding="utf-8")
        m_pack = re.search(r"(#pragma pack\(push, 1\).*?#pragma pack\(pop\))", src, re.S)
        assert m_pack is not None
        start_marker = "/* ============================================================================\n * USB-C Hot-Plug & xHCI Coordination"
        end_marker = "/* ============================================================================\n * Service Installation & SafeBoot Registration"
        s_idx = src.index(start_marker)
        e_idx = src.index(end_marker)
        usb_section = src[s_idx:e_idx]

        harness = tmp_path / "usb_recycle_harness.c"
        exe = tmp_path / "usb_recycle_harness"
        harness.write_text(
            f"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

typedef uint32_t DWORD;
typedef uint32_t ULONG;
typedef ULONG   *PULONG;
typedef int      BOOL;
typedef void    *HANDLE;
typedef void    *HMODULE;
typedef void    *PVOID;
typedef void    *LPVOID;
typedef wchar_t  WCHAR;
typedef const WCHAR *PCWSTR;
typedef WCHAR   *PWSTR;
typedef WCHAR   *LPWSTR;
typedef int      INIT_ONCE;
typedef INIT_ONCE *PINIT_ONCE;
typedef int      LONG;

#define TRUE  1
#define FALSE 0
#define WINAPI
#define CALLBACK
#define INIT_ONCE_STATIC_INIT 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define ERROR_SUCCESS           0u
#define ERROR_INVALID_FUNCTION  1u
#define ERROR_INVALID_HANDLE    6u
#define ERROR_INVALID_DATA      13u
#define ERROR_NOT_SUPPORTED     50u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_GEN_FAILURE       31u
#define WAIT_OBJECT_0           0u
#define WAIT_TIMEOUT            258u

#define FILE_DEVICE_UNKNOWN 0x00000022u
#define METHOD_BUFFERED     0u
#define FILE_ANY_ACCESS     0u
#define CTL_CODE(dt, fn, m, a) (((dt) << 16) | ((a) << 14) | ((fn) << 2) | (m))

#define ASIWIN_AGENT_VERSION "1.1.1"
#define IOCTL_ASIWIN_USB_HOTPLUG_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x883u, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ASIWIN_USB_RECYCLE       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x884u, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define ASIWIN_USB_MAX_PORTS 2u
#define ASIWIN_EL2_USB_HANDED_OFF (1ULL << 0)
#define ASIWIN_EL2_USB_SKIPPED    (1ULL << 1)
#define ASIWIN_EL2_USB_HALTED     (1ULL << 2)
#define ASIWIN_EL2_USB_RUNNING    (1ULL << 3)
#define ASIWIN_EL2_USB_STANDALONE (1ULL << 4)
#define ASIWIN_USB_RECYCLE_FLAG_FORCE_HALT 0x00000001u

{m_pack.group(1)}

static HANDLE g_stop_event = NULL;
static volatile LONG g_running_console = 0;
static wchar_t g_device_path[260] = L"\\\\\\\\.\\\\AsiWinLink";
static DWORD g_mock_last_err = 0;

static int _wcsicmp(const wchar_t *a, const wchar_t *b) {{
    while (*a && *b) {{
        wint_t ca = towlower((wint_t)*a++);
        wint_t cb = towlower((wint_t)*b++);
        if (ca != cb) return (int)ca - (int)cb;
    }}
    return (int)towlower((wint_t)*a) - (int)towlower((wint_t)*b);
}}
static int _wcsnicmp(const wchar_t *a, const wchar_t *b, size_t n) {{
    for (size_t i = 0; i < n; i++) {{
        if (!a[i] || !b[i]) return (int)towlower((wint_t)a[i]) - (int)towlower((wint_t)b[i]);
        wint_t ca = towlower((wint_t)a[i]);
        wint_t cb = towlower((wint_t)b[i]);
        if (ca != cb) return (int)ca - (int)cb;
    }}
    return 0;
}}
#define _snprintf  snprintf
#define _snwprintf swprintf

static int g_mock_stop_countdown = 0;
static HANDLE g_mock_open_handle = INVALID_HANDLE_VALUE;
static int g_mock_monitor_iter = 0;
static int g_mock_monitor_mode = 0;

static void agent_log(const char *fmt, ...) {{ (void)fmt; }}
static int vlink_is_stopping(void) {{
    if (g_mock_stop_countdown > 0) {{
        g_mock_stop_countdown--;
        return 0;
    }}
    return 1;
}}
static HANDLE open_asiwin_link(void) {{ return g_mock_open_handle; }}
static DWORD GetLastError(void) {{ return g_mock_last_err; }}
static void Sleep(DWORD ms) {{ (void)ms; }}
static BOOL CloseHandle(HANDLE h) {{ (void)h; return TRUE; }}
static DWORD WaitForSingleObject(HANDLE h, DWORD ms) {{
    (void)h;
    if (ms == 250u) {{
        g_mock_monitor_iter++;
    }}
    return (g_mock_stop_countdown > 0) ? WAIT_TIMEOUT : WAIT_OBJECT_0;
}}
static HANDLE CreateThread(void *a, size_t b, DWORD (*fn)(LPVOID), LPVOID p, DWORD f, DWORD *id) {{
    (void)a; (void)b; (void)fn; (void)p; (void)f; (void)id; return NULL;
}}
static BOOL InitOnceExecuteOnce(PINIT_ONCE io, BOOL (*cb)(PINIT_ONCE, PVOID, PVOID *), PVOID p, PVOID *c) {{
    if (!*io) {{
        cb(io, p, c);
        *io = 1;
    }}
    return TRUE;
}}

/* Mock state & call log */
static ASIWIN_USB_HOTPLUG_INFO g_mock_info;
static int g_mock_halt_after_polls = 0;
static int g_mock_state_polls = 0;
static int g_mock_ioctl_recycle_fail = 0;
static uint64_t g_mock_hvc_rc = 0;
static int g_mock_recycle_calls = 0;
static uint32_t g_mock_last_recycle_port = 99;
static uint32_t g_mock_last_recycle_flags = 0;

static int g_mock_get_parent_calls = 0;
static DWORD g_mock_parent_inst = 0x900u;
static DWORD g_mock_get_parent_cr = 0u;

static int g_mock_qrem_calls = 0;
static ULONG g_mock_qrem_flags = 0;
static DWORD g_mock_qrem_cr = 0u;
static ULONG g_mock_qrem_veto = 0u;

static int g_mock_setup_calls = 0;
static ULONG g_mock_setup_flags = 0;
static int g_mock_setup_fail_count = 0;
static int g_mock_setup_prob21_count = 0;

static int g_mock_disable_calls = 0;
static ULONG g_mock_disable_flags = 0;
static DWORD g_mock_disable_cr = 0x28u; /* real M2 default: CR_NOT_DISABLEABLE */
static int g_mock_enable_calls = 0;
static DWORD g_mock_enable_cr = 0u;
static int g_mock_reenum_calls = 0;
static DWORD g_mock_last_reenum_inst = 0;
static ULONG g_mock_last_reenum_flags = 0;
static DWORD g_mock_reenum_cr = 0u;
static int g_mock_reenum_recovers = 1;
static int g_mock_reenum_bumps_devinst = 0;

static DWORD g_mock_port1_devinst = 0x101u;
static ULONG g_mock_devnode_problem = 0u;
static DWORD g_mock_last_status_inst = 0u;

static int g_mock_direct_locate_ok = 1;
static int g_mock_phantom_only = 0;
static const wchar_t *g_mock_enum_ids[4] = {{ NULL, NULL, NULL, NULL }};
static char g_event_log[512];

static void log_evt(const char *tag) {{
    if (g_event_log[0] != '\\0') strcat(g_event_log, ",");
    strcat(g_event_log, tag);
}}

static DWORD mock_LocateDevNodeW(DWORD *out_inst, WCHAR *id, ULONG flags) {{
    if (g_mock_direct_locate_ok && flags == 0u && _wcsicmp(id, L"ACPI\\\\PNP0D10\\\\1") == 0) {{
        *out_inst = g_mock_port1_devinst;
        return 0u;
    }}
    if (g_mock_direct_locate_ok && flags == 0u && _wcsicmp(id, L"ACPI\\\\PNP0D10\\\\0") == 0) {{
        *out_inst = 0x100u;
        return 0u;
    }}
    if (!g_mock_direct_locate_ok && !g_mock_phantom_only && flags == 0u &&
        _wcsicmp(id, L"acpi\\\\pnp0d10\\\\1&0") == 0) {{
        *out_inst = 0x201u;
        return 0u;
    }}
    if (g_mock_phantom_only && flags == 1u && _wcsicmp(id, L"ACPI\\\\PNP0D10\\\\1") == 0) {{
        *out_inst = 0x301u;
        return 0u;
    }}
    return 0x0Du; /* CR_NO_SUCH_DEVNODE */
}}
static DWORD mock_GetParent(DWORD *out_parent, DWORD inst, ULONG flags) {{
    (void)inst; (void)flags;
    g_mock_get_parent_calls++;
    if (g_mock_get_parent_cr == 0u) {{
        *out_parent = g_mock_parent_inst;
    }}
    return g_mock_get_parent_cr;
}}
static DWORD mock_QueryAndRemoveSubTreeW(DWORD inst, ULONG *veto_type, LPWSTR veto_name, ULONG name_len, ULONG flags) {{
    (void)inst; (void)veto_name; (void)name_len;
    g_mock_qrem_calls++;
    g_mock_qrem_flags = flags;
    if (veto_type) {{
        *veto_type = g_mock_qrem_veto;
    }}
    log_evt("QUERY_REMOVE");
    if (g_mock_qrem_cr == 0u) {{
        g_mock_devnode_problem = 21u; /* CM_PROB_WILL_BE_REMOVED (real M2 observed state) */
    }}
    return g_mock_qrem_cr;
}}
static DWORD mock_SetupDevNode(DWORD inst, ULONG flags) {{
    (void)inst;
    g_mock_setup_calls++;
    g_mock_setup_flags = flags;
    log_evt("SETUP");
    if (g_mock_setup_fail_count > 0) {{
        g_mock_setup_fail_count--;
        return 0x13u; /* CR_FAILURE */
    }}
    if (g_mock_setup_prob21_count > 0) {{
        g_mock_setup_prob21_count--;
        g_mock_devnode_problem = 21u;
        return 0u; /* CR_SUCCESS, but status still shows problem=21 */
    }}
    g_mock_devnode_problem = 0u;
    return 0u;
}}
static DWORD mock_DisableDevNode(DWORD inst, ULONG flags) {{
    (void)inst;
    g_mock_disable_calls++;
    g_mock_disable_flags = flags;
    log_evt("DISABLE");
    if (g_mock_disable_cr == 0u) {{
        g_mock_devnode_problem = 22u; /* CM_PROB_DISABLED */
    }}
    return g_mock_disable_cr;
}}
static DWORD mock_EnableDevNode(DWORD inst, ULONG flags) {{
    (void)inst; (void)flags;
    g_mock_enable_calls++;
    log_evt("ENABLE");
    if (g_mock_enable_cr == 0u && g_mock_devnode_problem == 22u) {{
        g_mock_devnode_problem = 0u;
    }}
    return g_mock_enable_cr;
}}
static DWORD mock_GetDevNodeStatus(PULONG st, PULONG prob, DWORD inst, ULONG flags) {{
    (void)flags;
    g_mock_last_status_inst = inst;
    *st = (g_mock_devnode_problem == 0u) ? 0x0180000Au : 0x01800402u;
    *prob = g_mock_devnode_problem;
    return 0u;
}}
static DWORD mock_GetDeviceIdListSizeW(PULONG len, PCWSTR filter, ULONG flags) {{
    (void)filter; (void)flags;
    ULONG total = 1u;
    for (int i = 0; i < 4 && g_mock_enum_ids[i]; i++) {{
        total += (ULONG)wcslen(g_mock_enum_ids[i]) + 1u;
    }}
    *len = total;
    return 0u;
}}
static DWORD mock_GetDeviceIdListW(PCWSTR filter, PWSTR buf, ULONG buflen, ULONG flags) {{
    (void)filter; (void)flags;
    ULONG pos = 0;
    for (int i = 0; i < 4 && g_mock_enum_ids[i]; i++) {{
        size_t n = wcslen(g_mock_enum_ids[i]) + 1u;
        if (pos + n + 1u > buflen) return 0x1Au;
        memcpy(buf + pos, g_mock_enum_ids[i], n * sizeof(WCHAR));
        pos += (ULONG)n;
    }}
    buf[pos] = L'\\0';
    return 0u;
}}
static DWORD mock_ReenumerateDevNode(DWORD inst, ULONG flags) {{
    g_mock_reenum_calls++;
    g_mock_last_reenum_inst = inst;
    g_mock_last_reenum_flags = flags;
    log_evt(inst == g_mock_parent_inst ? "REENUM_PARENT" : "REENUM");
    if (g_mock_reenum_cr == 0u && g_mock_reenum_recovers) {{
        g_mock_devnode_problem = 0u;
        if (g_mock_reenum_bumps_devinst) {{
            g_mock_port1_devinst = 0x102u;
        }}
    }}
    return g_mock_reenum_cr;
}}

static HMODULE LoadLibraryW(PCWSTR name) {{
    assert(_wcsicmp(name, L"cfgmgr32.dll") == 0);
    return (HMODULE)(intptr_t)0xCAFE;
}}
static BOOL FreeLibrary(HMODULE h) {{ (void)h; return TRUE; }}
typedef void (*FARPROC_MOCK)(void);
static FARPROC_MOCK GetProcAddress(HMODULE h, const char *name) {{
    (void)h;
    if (strcmp(name, "CM_Locate_DevNodeW") == 0)           return (FARPROC_MOCK)mock_LocateDevNodeW;
    if (strcmp(name, "CM_Get_Parent") == 0)                return (FARPROC_MOCK)mock_GetParent;
    if (strcmp(name, "CM_Query_And_Remove_SubTreeW") == 0) return (FARPROC_MOCK)mock_QueryAndRemoveSubTreeW;
    if (strcmp(name, "CM_Setup_DevNode") == 0)             return (FARPROC_MOCK)mock_SetupDevNode;
    if (strcmp(name, "CM_Disable_DevNode") == 0)           return (FARPROC_MOCK)mock_DisableDevNode;
    if (strcmp(name, "CM_Enable_DevNode") == 0)            return (FARPROC_MOCK)mock_EnableDevNode;
    if (strcmp(name, "CM_Get_DevNode_Status") == 0)        return (FARPROC_MOCK)mock_GetDevNodeStatus;
    if (strcmp(name, "CM_Get_Device_ID_List_SizeW") == 0)  return (FARPROC_MOCK)mock_GetDeviceIdListSizeW;
    if (strcmp(name, "CM_Get_Device_ID_ListW") == 0)       return (FARPROC_MOCK)mock_GetDeviceIdListW;
    if (strcmp(name, "CM_Reenumerate_DevNode") == 0)       return (FARPROC_MOCK)mock_ReenumerateDevNode;
    return NULL;
}}

static BOOL DeviceIoControl(
    HANDLE h, DWORD code, LPVOID inb, DWORD inl, LPVOID outb, DWORD outl, DWORD *ret, void *ov)
{{
    (void)h; (void)ov;
    if (code == IOCTL_ASIWIN_USB_HOTPLUG_STATE) {{
        assert(outl == 144u);
        g_mock_state_polls++;
        if (g_mock_monitor_mode) {{
            if (g_mock_monitor_iter == 2) {{
                /* 3rd monitor iteration: simulate next replug incrementing connect_gen 1 -> 2 */
                g_mock_info.ports[1].connect_gen = 2u;
                g_mock_info.ports[1].recycle_pending = 1u;
                g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
            }}
        }}
        if ((g_mock_qrem_calls > 0 || g_mock_disable_calls > 0) &&
            g_mock_halt_after_polls > 0 &&
            g_mock_state_polls >= g_mock_halt_after_polls) {{
            g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
        }}
        memcpy(outb, &g_mock_info, sizeof(g_mock_info));
        *ret = (DWORD)sizeof(g_mock_info);
        return TRUE;
    }}
    if (code == IOCTL_ASIWIN_USB_RECYCLE) {{
        const ASIWIN_USB_RECYCLE_REQ *req = (const ASIWIN_USB_RECYCLE_REQ *)inb;
        ASIWIN_USB_RECYCLE_RESP *resp = (ASIWIN_USB_RECYCLE_RESP *)outb;
        assert(inl == 8u && outl == 24u);
        g_mock_recycle_calls++;
        g_mock_last_recycle_port = req->port_idx;
        g_mock_last_recycle_flags = req->flags;
        log_evt("RECYCLE");
        if (g_mock_ioctl_recycle_fail) {{
            g_mock_last_err = ERROR_GEN_FAILURE;
            *ret = 0;
            return FALSE;
        }}
        resp->hvc_rc = g_mock_hvc_rc;
        resp->el2_status_after = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
        resp->recycle_ok_count = (g_mock_hvc_rc == 0ULL) ? 1u : 0u;
        resp->reserved = 0u;
        *ret = (DWORD)sizeof(*resp);
        return TRUE;
    }}
    g_mock_last_err = ERROR_INVALID_FUNCTION;
    return FALSE;
}}

{usb_section}

static void reset_mock(void) {{
    memset(&g_mock_info, 0, sizeof(g_mock_info));
    g_mock_info.version = 1u;
    g_mock_info.port_count = 2u;
    g_mock_info.ports[0].port_idx = 0u;
    g_mock_info.ports[1].port_idx = 1u;
    g_mock_halt_after_polls = 0;
    g_mock_state_polls = 0;
    g_mock_ioctl_recycle_fail = 0;
    g_mock_hvc_rc = 0;
    g_mock_recycle_calls = 0;
    g_mock_last_recycle_port = 99;
    g_mock_last_recycle_flags = 0;
    g_mock_get_parent_calls = 0;
    g_mock_parent_inst = 0x900u;
    g_mock_get_parent_cr = 0u;
    g_mock_qrem_calls = 0;
    g_mock_qrem_flags = 0;
    g_mock_qrem_cr = 0u;
    g_mock_qrem_veto = 0u;
    g_mock_setup_calls = 0;
    g_mock_setup_flags = 0;
    g_mock_setup_fail_count = 0;
    g_mock_setup_prob21_count = 0;
    g_mock_disable_calls = 0;
    g_mock_disable_flags = 0;
    g_mock_disable_cr = 0x28u; /* CR_NOT_DISABLEABLE */
    g_mock_enable_calls = 0;
    g_mock_enable_cr = 0u;
    g_mock_reenum_calls = 0;
    g_mock_last_reenum_inst = 0;
    g_mock_last_reenum_flags = 0;
    g_mock_reenum_cr = 0u;
    g_mock_reenum_recovers = 1;
    g_mock_reenum_bumps_devinst = 0;
    g_mock_port1_devinst = 0x101u;
    g_mock_devnode_problem = 0u;
    g_mock_last_status_inst = 0u;
    g_mock_direct_locate_ok = 1;
    g_mock_phantom_only = 0;
    g_mock_enum_ids[0] = NULL;
    g_event_log[0] = '\\0';
}}

int main(void) {{
    HANDLE fake = (HANDLE)(intptr_t)0x1234;
    DEVINST di = 0;
    wchar_t wid[256];

    /* 1. Port 0 SKIPPED (tethered debug) -> fail closed, ZERO DevNode/recycle calls */
    reset_mock();
    g_mock_info.ports[0].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_SKIPPED;
    assert(recycle_usb_port(fake, 0) == 0);
    assert(g_mock_get_parent_calls == 0);
    assert(g_mock_qrem_calls == 0);
    assert(g_mock_disable_calls == 0);
    assert(g_mock_recycle_calls == 0);
    assert(g_mock_setup_calls == 0);
    assert(g_mock_enable_calls == 0);
    assert(g_mock_reenum_calls == 0);

    /* 2. ~0ULL (older m1n1) -> fail closed, ZERO DevNode/recycle calls */
    reset_mock();
    g_mock_info.ports[1].el2_status = ~0ULL;
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_qrem_calls == 0);
    assert(g_mock_disable_calls == 0);
    assert(g_mock_recycle_calls == 0);
    assert(g_mock_setup_calls == 0);

    /* 3. Not HANDED_OFF -> fail closed, ZERO DevNode/recycle calls */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_RUNNING;
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_qrem_calls == 0);
    assert(g_mock_disable_calls == 0);
    assert(g_mock_recycle_calls == 0);
    assert(g_mock_setup_calls == 0);

    /* 4. Live-proven M2 happy path Port 1:
     *    CM_Query_And_Remove_SubTreeW(NO_RESTART) -> halt poll ->
     *    IOCTL_ASIWIN_USB_RECYCLE(port=1, flags=1) -> CM_Setup_DevNode(READY) */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_RUNNING;
    g_mock_halt_after_polls = 3;
    assert(recycle_usb_port(fake, 1) == 1);
    assert(g_mock_get_parent_calls == 1);
    assert(g_mock_qrem_calls == 1);
    assert(g_mock_qrem_flags == CM_REMOVE_NO_RESTART);
    assert(g_mock_disable_calls == 0);
    assert(g_mock_recycle_calls == 1);
    assert(g_mock_last_recycle_port == 1u);
    assert(g_mock_last_recycle_flags == 1u);
    assert(g_mock_setup_calls == 1);
    assert(g_mock_setup_flags == CM_SETUP_DEVNODE_READY);
    assert(g_mock_enable_calls == 0);
    assert(g_mock_reenum_calls == 0);
    assert(g_mock_devnode_problem == 0u);
    assert(strcmp(g_event_log, "QUERY_REMOVE,RECYCLE,SETUP") == 0);

    /* 5. IOCTL_ASIWIN_USB_RECYCLE fails -> returns 0, MUST STILL call CM_Setup_DevNode */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
    g_mock_ioctl_recycle_fail = 1;
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_qrem_calls == 1);
    assert(g_mock_recycle_calls == 1);
    assert(g_mock_setup_calls == 1);
    assert(g_mock_devnode_problem == 0u);
    assert(strcmp(g_event_log, "QUERY_REMOVE,RECYCLE,SETUP") == 0);

    /* 6. hvc_rc != 0 AND first CM_Setup_DevNode fails -> retries CM_Setup_DevNode once after 150 ms */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
    g_mock_hvc_rc = 0xFFFFFFFFFFFFFFFFULL;
    g_mock_setup_fail_count = 1;
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_setup_calls == 2);
    assert(g_mock_enable_calls == 0);
    assert(g_mock_reenum_calls == 0);
    assert(strcmp(g_event_log, "QUERY_REMOVE,RECYCLE,SETUP,SETUP") == 0);

    /* 7. CM_Setup_DevNode succeeds first time but problem=21 persists -> retries once, succeeds -> returns 1 */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
    g_mock_setup_prob21_count = 1;
    assert(recycle_usb_port(fake, 1) == 1);
    assert(g_mock_setup_calls == 2);
    assert(g_mock_enable_calls == 0);
    assert(g_mock_reenum_calls == 0);
    assert(g_mock_devnode_problem == 0u);
    assert(strcmp(g_event_log, "QUERY_REMOVE,RECYCLE,SETUP,SETUP") == 0);

    /* 8a. CM_Setup_DevNode still leaves problem=21 after retry ->
     *     calls CM_Enable_DevNode + parent CM_Reenumerate_DevNode(SYNCHRONOUS) + re-locates -> recovers (1) */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
    g_mock_setup_prob21_count = 2;
    g_mock_reenum_recovers = 1;
    g_mock_reenum_bumps_devinst = 1;
    assert(recycle_usb_port(fake, 1) == 1);
    assert(g_mock_setup_calls == 2);
    assert(g_mock_enable_calls == 1);
    assert(g_mock_reenum_calls == 1);
    assert(g_mock_last_reenum_inst == 0x900u);
    assert(g_mock_last_reenum_flags == CM_REENUMERATE_SYNCHRONOUS);
    assert(g_mock_last_status_inst == 0x102u); /* verified re-located DevNode checked */
    assert(strcmp(g_event_log, "QUERY_REMOVE,RECYCLE,SETUP,SETUP,ENABLE,REENUM_PARENT") == 0);

    /* 8b. CM_Setup_DevNode fails twice AND fallback does not clear problem=21 -> returns 0 */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
    g_mock_setup_fail_count = 2;
    g_mock_reenum_recovers = 0;
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_setup_calls == 2);
    assert(g_mock_enable_calls == 1);
    assert(g_mock_reenum_calls == 1);
    assert(strcmp(g_event_log, "QUERY_REMOVE,RECYCLE,SETUP,SETUP,ENABLE,REENUM_PARENT") == 0);

    /* 9a. Veto abort (CR_REMOVE_VETOED): skips IOCTL_ASIWIN_USB_RECYCLE (no 0x144!), STILL runs restart: */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_RUNNING;
    g_mock_qrem_cr = CR_REMOVE_VETOED;
    g_mock_qrem_veto = 6u; /* PNP_VetoDevice */
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_qrem_calls == 1);
    assert(g_mock_disable_calls == 0);
    assert(g_mock_recycle_calls == 0);
    assert(g_mock_setup_calls == 1);
    assert(strcmp(g_event_log, "QUERY_REMOVE,SETUP") == 0);

    /* 9b. QueryAndRemove fails (non-veto) AND DisableDevNode returns CR_NOT_DISABLEABLE (0x28):
     *     aborts before IOCTL_ASIWIN_USB_RECYCLE (no 0x144!), STILL runs restart: */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_RUNNING;
    g_mock_qrem_cr = 0x13u; /* CR_FAILURE */
    g_mock_disable_cr = CR_NOT_DISABLEABLE;
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_qrem_calls == 1);
    assert(g_mock_disable_calls == 1);
    assert(g_mock_disable_flags == CM_DISABLE_UI_NOT_OK);
    assert(g_mock_recycle_calls == 0);
    assert(g_mock_setup_calls == 1);
    assert(strcmp(g_event_log, "QUERY_REMOVE,DISABLE,SETUP") == 0);

    /* 9c. QueryAndRemove returns CR_SUCCESS, but xHCI stays RUNNING for all 3000 ms ->
     *     aborts before IOCTL_ASIWIN_USB_RECYCLE (no 0x144!), STILL runs restart: */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_RUNNING;
    g_mock_halt_after_polls = 0; /* never halts */
    assert(recycle_usb_port(fake, 1) == 0);
    assert(g_mock_qrem_calls == 1);
    assert(g_mock_recycle_calls == 0);
    assert(g_mock_setup_calls == 1);
    assert(strcmp(g_event_log, "QUERY_REMOVE,SETUP") == 0);

    /* 10. Non-veto QueryAndRemove failure -> CM_Disable_DevNode fallback succeeds ->
     *     recycles -> re-enables + sets up cleanly */
    reset_mock();
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_RUNNING;
    g_mock_qrem_cr = 0x13u; /* CR_FAILURE */
    g_mock_disable_cr = 0u; /* CR_SUCCESS */
    g_mock_halt_after_polls = 2;
    assert(recycle_usb_port(fake, 1) == 1);
    assert(g_mock_qrem_calls == 1);
    assert(g_mock_disable_calls == 1);
    assert(g_mock_recycle_calls == 1);
    assert(g_mock_enable_calls == 1);
    assert(g_mock_setup_calls == 1);
    assert(strcmp(g_event_log, "QUERY_REMOVE,DISABLE,RECYCLE,ENABLE,SETUP") == 0);

    /* 11. find_xhci_devnode: enumerator fallback case-insensitive + &0 suffix + phantom fallback */
    reset_mock();
    g_mock_direct_locate_ok = 0;
    g_mock_enum_ids[0] = L"ACPI\\\\PNP0D10\\\\0&0";
    g_mock_enum_ids[1] = L"acpi\\\\pnp0d10\\\\1&0";
    g_mock_enum_ids[2] = NULL;
    assert(find_xhci_devnode(1, &di, wid, 256) == 1);
    assert(di == 0x201u);
    assert(_wcsicmp(wid, L"acpi\\\\pnp0d10\\\\1&0") == 0);
    assert(find_xhci_devnode(0, &di, wid, 256) == 0);

    reset_mock();
    g_mock_direct_locate_ok = 0;
    g_mock_phantom_only = 1;
    assert(find_xhci_devnode(1, &di, wid, 256) == 1);
    assert(di == 0x301u);

    /* 12. format_el2_usb_status & format_fourcc sanity */
    {{
        char fcc[5];
        char desc[64];
        format_fourcc(0x20505041u, fcc);
        assert(strcmp(fcc, "APP ") == 0);
        format_el2_usb_status(ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_STANDALONE, desc, sizeof(desc));
        assert(strcmp(desc, "HANDED_OFF|STANDALONE") == 0);
        format_el2_usb_status(~0ULL, desc, sizeof(desc));
        assert(strcmp(desc, "UNSUPPORTED (~0ULL)") == 0);
    }}

    /* 13. UsbHotplugMonitorThread: ignores SKIPPED Port 0, deduplicates gen 1, fires again on gen 2 in ONE run */
    reset_mock();
    g_mock_open_handle = fake;
    g_stop_event = (HANDLE)(intptr_t)0x5678;
    g_mock_monitor_iter = 0;
    g_mock_monitor_mode = 1;
    g_mock_info.ports[0].recycle_pending = 1u;
    g_mock_info.ports[0].connect_gen = 1u;
    g_mock_info.ports[0].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_SKIPPED;
    g_mock_info.ports[1].recycle_pending = 1u;
    g_mock_info.ports[1].connect_gen = 1u;
    g_mock_info.ports[1].plug_present = 1u;
    g_mock_info.ports[1].el2_status = ASIWIN_EL2_USB_HANDED_OFF | ASIWIN_EL2_USB_HALTED;
    /* iter 0: gen=1 -> recycle #1; iter 1: gen=1 -> deduped; iter 2: gen=2 -> recycle #2 */
    g_mock_stop_countdown = 3;
    assert(UsbHotplugMonitorThread(NULL) == 0);
    assert(g_mock_monitor_iter == 3);
    assert(g_mock_qrem_calls == 2);
    assert(g_mock_recycle_calls == 2);
    assert(g_mock_last_recycle_port == 1u);
    assert(g_mock_setup_calls == 2);
    assert(g_mock_disable_calls == 0);
    assert(g_mock_enable_calls == 0);

    printf("ALL_MOCK_USB_TESTS_PASSED\\n");
    return 0;
}}
""",
            encoding="utf-8",
        )
        subprocess.run(
            ["clang", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", str(harness), "-o", str(exe)],
            check=True,
        )
        out = subprocess.check_output([str(exe)], text=True).strip()
        assert out == "ALL_MOCK_USB_TESTS_PASSED"


# ============================================================================
# 2. VLink Wire Framing, CRC-32, Mock Loopback Client, & CLI Parsing Tests
# ============================================================================


class MockLoopbackAgentTransport:
    """In-memory mock AsiWinAgent implementing the exact VLNK wire protocol for host client testing."""

    def __init__(self) -> None:
        self._rx = bytearray()
        self._tx = bytearray()
        self.files: dict[str, bytearray] = {}
        self.reboot_calls: list[tuple[int, int]] = []
        self.prepend_noise = b""

    def write(self, data: bytes) -> int:
        self._rx.extend(data)
        self._process()
        return len(data)

    def read(self, n: int) -> bytes:
        if not self._tx:
            return b""
        take = min(n, len(self._tx))
        out = bytes(self._tx[:take])
        del self._tx[:take]
        return out

    def _reply(self, cmd: int, seq: int, payload: bytes, err: bool = False) -> None:
        rcmd = (ctl.VLINK_RESP_ERR_BIT if err else ctl.VLINK_RESP_OK_BIT) | cmd
        if self.prepend_noise:
            self._tx.extend(self.prepend_noise)
            self.prepend_noise = b""
        self._tx.extend(ctl.pack_frame(rcmd, seq, payload))

    def _process(self) -> None:
        while len(self._rx) >= ctl.VLINK_HDR_SIZE:
            _, cmd, seq, plen, _ = struct.unpack_from(ctl.VLINK_HDR_FMT, self._rx, 0)
            if len(self._rx) < ctl.VLINK_HDR_SIZE + plen:
                return
            raw = bytes(self._rx[: ctl.VLINK_HDR_SIZE + plen])
            del self._rx[: ctl.VLINK_HDR_SIZE + plen]
            frame = ctl.unpack_frame(raw)

            if frame.cmd == ctl.VLINK_CMD_PING:
                info = {
                    "hostname": "M2-WIN11",
                    "os_build": "10.0.26100.1742 (24H2)",
                    "uptime_ms": 42000,
                    "safeboot": 0,
                    "safeboot_name": "normal",
                    "agent_version": "1.0.0",
                }
                self._reply(ctl.VLINK_CMD_PING, frame.seq, json.dumps(info).encode("utf-8"))
            elif frame.cmd == ctl.VLINK_CMD_EXEC:
                _, cmd_len = struct.unpack_from("<II", frame.payload, 0)
                cmd_str = frame.payload[8 : 8 + cmd_len].decode("utf-8")
                if "FAIL_ME" in cmd_str:
                    out = b"simulated error\n"
                    self._reply(ctl.VLINK_CMD_EXEC, frame.seq, struct.pack("<III", 5, 0, len(out)) + out)
                else:
                    out = f"RAN:{cmd_str}\n".encode("utf-8")
                    self._reply(ctl.VLINK_CMD_EXEC, frame.seq, struct.pack("<III", 0, 0, len(out)) + out)
            elif frame.cmd == ctl.VLINK_CMD_UPLOAD:
                flags, want_crc, path_len, data_len = struct.unpack_from("<IIII", frame.payload, 0)
                rpath = frame.payload[16 : 16 + path_len].decode("utf-8")
                data = frame.payload[16 + path_len : 16 + path_len + data_len]
                got_crc = ctl.crc32_bytes(data)
                if got_crc != want_crc:
                    self._reply(ctl.VLINK_CMD_UPLOAD, frame.seq, b"crc mismatch", err=True)
                else:
                    if flags & ctl.VLINK_UPLOAD_FLAG_APPEND:
                        self.files.setdefault(rpath, bytearray()).extend(data)
                    else:
                        self.files[rpath] = bytearray(data)
                    self._reply(
                        ctl.VLINK_CMD_UPLOAD,
                        frame.seq,
                        struct.pack("<III", len(data), got_crc, 0),
                    )
            elif frame.cmd == ctl.VLINK_CMD_DOWNLOAD:
                offset, max_b, path_len = struct.unpack_from("<QII", frame.payload, 0)
                rpath = frame.payload[16 : 16 + path_len].decode("utf-8")
                if rpath not in self.files:
                    self._reply(ctl.VLINK_CMD_DOWNLOAD, frame.seq, b"not found", err=True)
                else:
                    blob = bytes(self.files[rpath])
                    chunk = blob[offset : offset + max_b]
                    self._reply(
                        ctl.VLINK_CMD_DOWNLOAD,
                        frame.seq,
                        struct.pack("<QQII", len(blob), offset, len(chunk), ctl.crc32_bytes(chunk)) + chunk,
                    )
            elif frame.cmd == ctl.VLINK_CMD_REBOOT:
                flags, delay = struct.unpack_from("<II", frame.payload, 0)
                self.reboot_calls.append((flags, delay))
                self._reply(ctl.VLINK_CMD_REBOOT, frame.seq, b'{"rebooting":true}')


class TestVLinkProtocolAndCli:
    def test_frame_pack_unpack_and_corruption_rejection(self) -> None:
        raw = ctl.pack_frame(ctl.VLINK_CMD_PING, seq=42, payload=b"hello-vlink")
        assert raw[:4] == b"VLNK"
        fr = ctl.unpack_frame(raw)
        assert fr.magic == 0x4B4E4C56
        assert fr.cmd == ctl.VLINK_CMD_PING
        assert fr.seq == 42
        assert fr.payload == b"hello-vlink"

        # Flip 1 bit in payload -> CRC mismatch
        bad_payload = bytearray(raw)
        bad_payload[-1] ^= 0x01
        with pytest.raises(ctl.VLinkProtocolError, match="CRC-32 mismatch"):
            ctl.unpack_frame(bytes(bad_payload))

        # Flip 1 bit in seq header -> CRC mismatch
        bad_hdr = bytearray(raw)
        bad_hdr[8] ^= 0x01
        with pytest.raises(ctl.VLinkProtocolError, match="CRC-32 mismatch"):
            ctl.unpack_frame(bytes(bad_hdr))

        # Bad magic
        bad_magic = b"NOPE" + raw[4:]
        with pytest.raises(ctl.VLinkProtocolError, match="invalid VLNK magic"):
            ctl.unpack_frame(bad_magic)

        # Truncated
        with pytest.raises(ctl.VLinkProtocolError, match="truncated"):
            ctl.unpack_frame(raw[:-2])

    def test_stream_resync_over_leading_noise_and_tiny_reads(self) -> None:
        frame = ctl.pack_frame(ctl.VLINK_RESP_OK_BIT | ctl.VLINK_CMD_PING, 9, b'{"ok":true}')
        wire = bytearray(b"\x00\xffVLVLN" + frame)  # tricky partial magic prefix before real "VLNK"

        def trickle_read(n: int) -> bytes:
            take = min(n, 3, len(wire))
            out = bytes(wire[:take])
            del wire[:take]
            return out

        got = ctl.read_frame_from_stream(trickle_read, timeout_s=2.0)
        assert got.seq == 9
        assert got.payload == b'{"ok":true}'

    def test_download_decode_rejects_corrupt_chunk_crc(self) -> None:
        bad = struct.pack("<QQII", 4, 0, 4, 0xDEADBEEF) + b"ABCD"
        with pytest.raises(ctl.VLinkProtocolError, match="CRC-32 mismatch"):
            ctl.decode_download_response(bad)

    def test_loopback_client_ping_exec_upload_download_reboot(self, tmp_path: Path) -> None:
        tr = MockLoopbackAgentTransport()
        tr.prepend_noise = b"\r\n[boot noise]\r\n"
        client = ctl.VLinkClient(tr)

        ping = client.ping()
        assert ping["hostname"] == "M2-WIN11"
        assert ping["safeboot"] == 0

        res_ok = client.exec("ver")
        assert res_ok["exit_code"] == 0
        assert "RAN:ver" in res_ok["output"]

        res_fail = client.exec("FAIL_ME")
        assert res_fail["exit_code"] == 5

        # Multi-chunk upload + download roundtrip with CRC-32 verification
        blob = (b"ASIWIN-DRIVER-BINARY-BLOCK-" * 500) + b"\x00\xff\xaa\x55"
        up = client.upload_bytes("C:\\AsiWinStage\\ApplePower.sys", blob, chunk_size=1024)
        assert up["bytes_written"] == len(blob)
        assert up["chunks"] > 5
        assert up["crc32"] == ctl.crc32_bytes(blob)

        dl_path = tmp_path / "downloaded.sys"
        dl = client.download_file("C:\\AsiWinStage\\ApplePower.sys", dl_path, chunk_size=777)
        assert dl["bytes"] == len(blob)
        assert dl["crc32"] == up["crc32"]
        assert dl_path.read_bytes() == blob

        # Missing file returns VLinkRemoteError
        with pytest.raises(ctl.VLinkRemoteError, match="not found"):
            client.download_bytes("C:\\DoesNotExist.bin")

        # Reboot
        rb = client.reboot(force=True, delay_sec=2)
        assert rb["rebooting"] is True
        assert tr.reboot_calls == [(ctl.VLINK_REBOOT_FLAG_FORCE, 2)]

    def test_cli_parses_all_10_subcommands_and_enforces_safe_tty(self) -> None:
        ap = ctl.build_parser()
        cases = [
            ["ping"],
            ["exec", "pnputil", "/enum-devices"],
            ["upload", "/tmp/a.sys", "C:\\AsiWinStage\\a.sys"],
            ["download", "C:\\Windows\\ntbtlog.txt", "/tmp/ntbtlog.txt"],
            ["diag", "--full"],
            ["swap-driver", "ApplePower", "--reboot"],
            ["test-vhdx", "--driver", "AppleAns", "--reboot"],
            ["rollback", "--driver-inf", "oem14.inf", "--clear-bootsequence"],
            ["sac", "--cmd", "ch"],
            ["kd-bridge", "--listen", "127.0.0.1:50001"],
        ]
        for argv in cases:
            ns = ap.parse_args(argv)
            assert ns.subcmd == argv[0]
            assert ns.dev == "/dev/cu.usbmodemJYP7XYVJC93"

        with pytest.raises(ValueError, match="REFUSED"):
            ctl.assert_safe_tty("/dev/disk0")
        assert ctl.assert_safe_tty("/dev/cu.usbmodemJYP7XYVJC93") == "/dev/cu.usbmodemJYP7XYVJC93"


# ============================================================================
# 3. 10-Second Incremental Single-Driver WDK Build Tests
# ============================================================================


class TestIncrementalWdkBuilder:
    def test_parse_driver_selection_variants(self) -> None:
        projects = wdk.discover_vcxproj_projects(wdk.DRIVERS_ROOT)
        assert len(projects) >= 7

        # Default (None) -> unfiltered full build
        sel_all = wdk.parse_driver_selection(None, projects)
        assert sel_all["filtered"] is False
        assert sel_all["build_agent"] is False
        assert len(sel_all["kernel_projects"]) == len(projects)

        # Comma-separated kernel drivers
        sel_multi = wdk.parse_driver_selection(
            ["AppleAns,ApplePower,AppleAgx,AppleAudio,AppleInput"], projects
        )
        assert sel_multi["filtered"] is True
        assert sel_multi["build_agent"] is False
        assert sel_multi["selected_names"] == [
            "AppleAns",
            "ApplePower",
            "AppleAgx",
            "AppleAudio",
            "AppleInput",
        ]

        # Repeatable + AsiWinAgent usermode target
        sel_agent = wdk.parse_driver_selection(["AsiWinAgent"], projects)
        assert sel_agent["filtered"] is True
        assert sel_agent["build_agent"] is True
        assert sel_agent["kernel_projects"] == []
        assert sel_agent["selected_names"] == ["AsiWinAgent"]

        sel_mix = wdk.parse_driver_selection(["ApplePower", "AsiWinAgent"], projects)
        assert sel_mix["build_agent"] is True
        assert [p["name"] for p in sel_mix["kernel_projects"]] == ["ApplePower"]

        # Unknown driver rejected
        with pytest.raises(ValueError, match="Unknown --driver"):
            wdk.parse_driver_selection(["NonExistentDriver"], projects)

    def test_sync_tree_incremental_copies_only_deltas_and_preserves_build_objs(self, tmp_path: Path) -> None:
        src = tmp_path / "src"
        dst = tmp_path / "dst"
        (src / "win").mkdir(parents=True)
        (src / "win" / "a.c").write_text("int a = 1;\n", encoding="utf-8")
        (src / "win" / "b.c").write_text("int b = 2;\n", encoding="utf-8")

        st1 = wdk.sync_tree_incremental(src, dst)
        assert st1 == {"copied": 2, "unchanged": 0, "removed": 0}

        # Simulate MSBuild output artifacts inside dst/win/ARM64/Release
        (dst / "win" / "ARM64" / "Release").mkdir(parents=True)
        obj = dst / "win" / "ARM64" / "Release" / "a.obj"
        obj.write_bytes(b"OBJDATA")

        # Second sync without changes -> 0 copies, ARM64 obj preserved
        st2 = wdk.sync_tree_incremental(src, dst)
        assert st2 == {"copied": 0, "unchanged": 2, "removed": 0}
        assert obj.is_file()

        # Modify 1 file and remove 1 file
        (src / "win" / "a.c").write_text("int a = 999;\n", encoding="utf-8")
        (src / "win" / "b.c").unlink()
        st3 = wdk.sync_tree_incremental(src, dst)
        assert st3 == {"copied": 1, "unchanged": 0, "removed": 1}
        assert obj.is_file()

    def test_guest_ps_cmd_clean_vs_incremental_and_agent(self) -> None:
        clean_cmd = wdk.build_guest_powershell_command(
            guest_repo="\\\\Mac\\Home\\Documents\\Stage\\repo",
            guest_out="\\\\Mac\\Home\\Documents\\Stage\\wdk-signed",
            configuration="Release",
            incremental=False,
        )
        assert "Remove-Item -Recurse -Force $local" in clean_cmd
        assert "-TargetProjects" not in clean_cmd

        inc_cmd = wdk.build_guest_powershell_command(
            guest_repo="\\\\Mac\\Home\\Documents\\Stage\\repo",
            guest_out="\\\\Mac\\Home\\Documents\\Stage\\wdk-signed",
            configuration="Release",
            incremental=True,
            target_projects_rel=["drivers/apple-power/win/ApplePower.vcxproj"],
            build_agent=True,
        )
        assert "Remove-Item -Recurse -Force $local" not in inc_cmd
        assert "robocopy" in inc_cmd
        assert "-MergeManifest" in inc_cmd
        assert "-TargetProjects @('drivers\\apple-power\\win\\ApplePower.vcxproj')" in inc_cmd
        assert "-BuildAgent" in inc_cmd

    def test_cli_flags_driver_and_incremental(self) -> None:
        ap = wdk.build_arg_parser()
        ns = ap.parse_args(["--build", "--incremental", "--driver", "AppleAns,ApplePower", "--driver", "AsiWinAgent"])
        assert ns.build is True
        assert ns.incremental is True
        assert ns.driver == ["AppleAns,ApplePower", "AsiWinAgent"]


# ============================================================================
# 4. 4-Entry Brick-Proof BCD Script Lint & Content Tests
# ============================================================================


class TestFourEntryBcdScript:
    BCD_CMD = TOOLS_DIR / "setup_4entry_bcd.cmd"

    def test_passes_strict_winpe_cmd_linter_with_zero_issues(self) -> None:
        errs = lint_winpe_cmd.lint_cmd(self.BCD_CMD, lint_winpe_cmd.KNOWN_WINPE_SYSTEM32)
        assert errs == [], f"lint_winpe_cmd reported errors: {errs}"
        raw = self.BCD_CMD.read_bytes()
        assert not raw.startswith(b"\xef\xbb\xbf")
        assert b"\r\n" in raw

    def test_contains_all_required_bcd_and_crashcontrol_settings(self) -> None:
        txt = self.BCD_CMD.read_text(encoding="ascii")
        for expected in (
            "/set {default} ems on",
            "/set {default} bootlog yes",
            "/set {default} testsigning on",
            "/set {default} nointegritychecks on",
            "/set {default} hypervisorlaunchtype off",
            "safeboot minimal",
            "CrashDumpEnabled /t REG_DWORD /d 3",
            "/vhdx",
            "/bootsequence",
        ):
            assert expected in txt, f"Missing expected BCD/CrashControl command: {expected}"


# ============================================================================
# 5. Rapid Driver Dev Cycle Orchestrator Tests
# ============================================================================


class FakeCycleVLinkClient:
    def __init__(self, *, fail_diag: bool = False) -> None:
        self.fail_diag = fail_diag
        self.uploaded: list[tuple[str, str]] = []
        self.exec_log: list[str] = []
        self.reboots = 0
        self._post_install = False

    def ping(self, timeout_s: float = 5.0) -> dict[str, Any]:
        return {"hostname": "M2-WIN11", "safeboot": 0}

    def upload_file(self, local_path: Path, remote_path: str) -> dict[str, Any]:
        self.uploaded.append((local_path.name, remote_path))
        return {"remote_path": remote_path, "bytes_written": local_path.stat().st_size, "crc32": 0x12345678}

    def exec(self, command: str, timeout_ms: int = 60000) -> dict[str, Any]:
        self.exec_log.append(command)
        if command == "pnputil /enum-drivers":
            out = "Published Name: oem1.inf\n"
            if self._post_install:
                out += "Published Name: oem15.inf\n"
            return {"exit_code": 0, "output": out, "timed_out": False}
        if command.startswith("pnputil /add-driver"):
            self._post_install = True
            return {"exit_code": 0, "output": "Published Name: oem15.inf\nDriver package added.\n", "timed_out": False}
        if "asiwin_diag.exe" in command:
            if self.fail_diag:
                return {"exit_code": 1, "output": "[FAIL] ApplePower SMC probe failed\n", "timed_out": False}
            return {"exit_code": 0, "output": "[PASS] All hardware checks passed\n", "timed_out": False}
        if "pnputil /enum-devices /problem" in command:
            return {"exit_code": 0, "output": "No problem devices.\n", "timed_out": False}
        return {"exit_code": 0, "output": "OK\n", "timed_out": False}

    def reboot(self, force: bool = False, poweroff: bool = False, delay_sec: int = 1) -> dict[str, Any]:
        self.reboots += 1
        return {"rebooting": True}


class TestDevDriverCycle:
    def _make_fake_signed_pkg(self, root: Path, driver: str) -> None:
        d = root / driver
        d.mkdir(parents=True, exist_ok=True)
        (d / f"{driver}.sys").write_bytes(b"SYS")
        (d / f"{driver}.inf").write_text("[Version]\n", encoding="utf-8")
        (d / f"{driver}.cat").write_bytes(b"CAT")

    def test_auto_mode_selects_vhdx_for_appleans_and_hotswap_for_applepower(self) -> None:
        assert cycle.resolve_deploy_mode("auto", ["AppleAns"]) == "vhdx"
        assert cycle.resolve_deploy_mode("auto", ["ApplePower", "AppleAudio"]) == "hotswap"

    def test_hotswap_happy_path(self, tmp_path: Path) -> None:
        self._make_fake_signed_pkg(tmp_path, "ApplePower")
        fake_ctl = FakeCycleVLinkClient(fail_diag=False)
        cmds_run: list[list[str]] = []

        def fake_runner(cmd: list[str], cwd: Path | None) -> tuple[int, str]:
            cmds_run.append(cmd)
            return 0, "OK"

        orch = cycle.DriverCycleOrchestrator(
            drivers=["ApplePower"],
            mode="auto",
            signed_root=tmp_path,
            cmd_runner=fake_runner,
            client_factory=lambda _dev: fake_ctl,
            sleep_fn=lambda _s: None,
        )
        rep = orch.run()
        assert rep["ok"] is True
        assert rep["mode"] == "hotswap"
        assert rep["rolled_back"] is False
        assert len(fake_ctl.uploaded) == 3
        assert any("--incremental" in c and "--driver" in c for c in cmds_run)

    def test_diag_failure_triggers_auto_rollback(self, tmp_path: Path) -> None:
        self._make_fake_signed_pkg(tmp_path, "ApplePower")
        fake_ctl = FakeCycleVLinkClient(fail_diag=True)

        orch = cycle.DriverCycleOrchestrator(
            drivers=["ApplePower"],
            mode="hotswap",
            signed_root=tmp_path,
            cmd_runner=lambda _cmd, _cwd: (0, "OK"),
            client_factory=lambda _dev: fake_ctl,
            sleep_fn=lambda _s: None,
        )
        rep = orch.run()
        assert rep["ok"] is False
        assert rep["rolled_back"] is True
        assert any('pnputil /delete-driver "oem15.inf" /uninstall /force' in c for c in fake_ctl.exec_log)

    def test_vhdx_oneshot_cycle_and_rollback_on_diag_fail(self, tmp_path: Path) -> None:
        self._make_fake_signed_pkg(tmp_path, "AppleAns")
        fake_ctl = FakeCycleVLinkClient(fail_diag=True)

        orch = cycle.DriverCycleOrchestrator(
            drivers=["AppleAns"],
            mode="auto",
            signed_root=tmp_path,
            cmd_runner=lambda _cmd, _cwd: (0, "OK"),
            client_factory=lambda _dev: fake_ctl,
            sleep_fn=lambda _s: None,
        )
        rep = orch.run()
        assert rep["mode"] == "vhdx"
        assert rep["ok"] is False
        assert rep["rolled_back"] is True
        assert any("setup_4entry_bcd.cmd /vhdx" in c for c in fake_ctl.exec_log)
        assert any("bcdedit /deletevalue {bootmgr} bootsequence" in c for c in fake_ctl.exec_log)
        # 1 reboot into 1-shot VHDX + 1 rollback reboot to Golden OS
        assert fake_ctl.reboots == 2

    def test_unit_test_failure_aborts_before_build_and_upload(self, tmp_path: Path) -> None:
        fake_ctl = FakeCycleVLinkClient()
        calls: list[list[str]] = []

        def failing_unit_runner(cmd: list[str], cwd: Path | None) -> tuple[int, str]:
            calls.append(cmd)
            return 2, "UNIT TEST FAILED"

        orch = cycle.DriverCycleOrchestrator(
            drivers=["AppleAgx"],
            signed_root=tmp_path,
            cmd_runner=failing_unit_runner,
            client_factory=lambda _dev: fake_ctl,
        )
        rep = orch.run()
        assert rep["ok"] is False
        assert len(calls) == 1
        assert len(fake_ctl.uploaded) == 0

    def test_dry_run_exits_cleanly(self, tmp_path: Path) -> None:
        rc = cycle.main(["--driver", "ApplePower,AppleInput", "--dry-run", "--json"])
        assert rc == 0

#!/usr/bin/env python3
"""
Live Windows 11 ARM64 Kernel / BugCheck / Framebuffer inspector over m1n1 USB-C proxy.
Strictly read-only (NEVER writes disk, NVRAM, or PMU).
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import stat
import struct
import sys
import zlib
from pathlib import Path
from typing import Any, Callable

def _discover_usbmodem_dev(env_var: str, suffix: str, fallback: str) -> str:
    override = os.environ.get(env_var, "").strip()
    if override:
        return override
    matches = sorted(glob.glob(f"/dev/cu.usbmodem*{suffix}"))
    return matches[0] if matches else fallback


M1N1_PROXY = Path("/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient")
DEFAULT_DEV = _discover_usbmodem_dev("ASIWIN_M1N1_DEV", "1", "/dev/cu.usbmodemASIWIN0001")
DEFAULT_FB_ADDR = 0xBE18B0000
DEFAULT_FB_WIDTH = 2560
DEFAULT_FB_HEIGHT = 1664
DEFAULT_FB_STRIDE = 10240

# CRITICAL SAFETY: NEVER use ProxyUtils default m1n1_heap=128 MiB, which overlaps
# live M4 guest RAM at 0x1001a000000. Keep proxy heap compact (2 MiB / 4 MiB).
INSPECT_HEAP_SIZE = 2 * 1024 * 1024
INSPECT_M1N1_HEAP = 4 * 1024 * 1024
EXC_INFO_SIZE = 46 * 8  # 368 bytes (matches struct exc_info in m1n1 exception.h)

KNOWN_DISPLAY_PROFILES: dict[str, tuple[int, int, int, int]] = {
    "mac14_2": (0xBE18B0000, 2560, 1664, 10240),
    "t8112": (0xBE18B0000, 2560, 1664, 10240),
    "mac14_15": (0xBE2000000, 2880, 1864, 11520),
    "j415": (0xBE2000000, 2880, 1864, 11520),
    "mac16_13": (0x103E0BB0000, 2880, 1864, 11520),
    "j715": (0x103E0BB0000, 2880, 1864, 11520),
    "t8132": (0x103E0BB0000, 2880, 1864, 11520),
    "mac16_7": (0x105FE000000, 3024, 1964, 12096),
    "t6040": (0x105FE000000, 3024, 1964, 12096),
    "mac16_5": (0x10BD1474000, 3456, 2234, 13824),
    "t6041": (0x10BD1474000, 3456, 2234, 13824),
}

_META_M2_J413: dict[str, int] = {
    "fb_base": 0xBE18B0000,
    "width": 2560,
    "height": 1664,
    "stride": 10240,
    "depth": 0x1001E,
    "phys_base": 0x801FBC000,
    "mem_size": 0x3DC5AC000,
    "cpu_count": 8,
    "boot_cpu": 4,
}
_META_M2_J415: dict[str, int] = {
    "fb_base": 0xBE2000000,
    "width": 2880,
    "height": 1864,
    "stride": 11520,
    "depth": 0x1001E,
    "phys_base": 0x801FBC000,
    "mem_size": 0x3DC5AC000,
    "cpu_count": 8,
    "boot_cpu": 4,
}
_META_M4_J715: dict[str, int] = {
    "fb_base": 0x103E0BB0000,
    "width": 2880,
    "height": 1864,
    "stride": 11520,
    "depth": 0x1001E,
    "phys_base": 0x10002780000,
    "mem_size": 0x3D9A00000,
    "cpu_count": 10,
    "boot_cpu": 6,
}
_META_M4_T6040: dict[str, int] = {
    "fb_base": 0x105FE000000,
    "width": 3024,
    "height": 1964,
    "stride": 12096,
    "depth": 0x1001E,
    "phys_base": 0x10002780000,
    "mem_size": 0x5D9A00000,
    "cpu_count": 14,
    "boot_cpu": 4,
}
_META_M4_T6041: dict[str, int] = {
    "fb_base": 0x10BD1474000,
    "width": 3456,
    "height": 2234,
    "stride": 13824,
    "depth": 0x1001E,
    "phys_base": 0x10002780000,
    "mem_size": 0xBD0000000,
    "cpu_count": 16,
    "boot_cpu": 4,
}

KNOWN_PROFILE_METADATA: dict[str, dict[str, int]] = {
    "mac14_2": dict(_META_M2_J413),
    "t8112": dict(_META_M2_J413),
    "mac14_15": dict(_META_M2_J415),
    "j415": dict(_META_M2_J415),
    "mac16_13": dict(_META_M4_J715),
    "j715": dict(_META_M4_J715),
    "t8132": dict(_META_M4_J715),
    "mac16_7": dict(_META_M4_T6040),
    "t6040": dict(_META_M4_T6040),
    "mac16_5": dict(_META_M4_T6041),
    "t6041": dict(_META_M4_T6041),
}


def normalize_profile_key(profile: str) -> str:
    return re.sub(r"[^a-z0-9]+", "_", str(profile).strip().lower()).strip("_")


def get_profile_metadata(profile: str | None) -> dict[str, int] | None:
    if profile is None:
        return None
    pkey = normalize_profile_key(profile)
    if pkey not in KNOWN_PROFILE_METADATA:
        raise ValueError(
            f"Unknown display profile {profile!r}; expected one of {sorted(KNOWN_DISPLAY_PROFILES)}"
        )
    return dict(KNOWN_PROFILE_METADATA[pkey])


def resolve_hw30(
    hw30_arg: bool = False,
    *,
    no_hw30_arg: bool = False,
    ba: Any = None,
    profile: str | None = None,
) -> bool:
    """Resolve whether 30-bit hardware panel pixel decoding should be enabled."""
    if no_hw30_arg:
        return False
    if hw30_arg:
        return True
    video = getattr(ba, "video", None) if ba is not None else None
    live_depth = getattr(video, "depth", None) if video is not None else None
    if isinstance(live_depth, int) and live_depth > 0:
        return (live_depth & 0xFF) == 30
    meta = get_profile_metadata(profile)
    if meta is not None and (int(meta.get("depth", 0)) & 0xFF) == 30:
        return True
    return False


def infer_cpu_count(
    *,
    profile: str | None = None,
    ba: Any = None,
    cpu_count_arg: int | None = None,
) -> int:
    if cpu_count_arg is not None and int(cpu_count_arg) > 0:
        return int(cpu_count_arg)
    if profile is not None:
        meta = get_profile_metadata(profile)
        if meta is not None and meta.get("cpu_count", 0) > 0:
            return int(meta["cpu_count"])
    phys_base = getattr(ba, "phys_base", None) if ba is not None else None
    if isinstance(phys_base, int) and phys_base >= 0x10000000000:
        return 16
    return 8


def _assert_no_m1n1_setup() -> None:
    assert "m1n1.setup" not in sys.modules, "SAFETY VIOLATION: m1n1.setup must NEVER be imported"
    assert "m1n1.hw.pmu" not in sys.modules, "SAFETY VIOLATION: m1n1.hw.pmu must NEVER be imported"


_assert_no_m1n1_setup()


def assert_safe_tty(device: str) -> str:
    """Allow ONLY /dev/cu.usbmodem* m1n1 proxy TTYs; refuse disks, block devices, and built-in ports."""
    norm = os.path.normpath(device)
    if not norm.startswith("/dev/cu.usbmodem"):
        raise ValueError(
            f"REFUSED unsafe serial device {device!r}: only /dev/cu.usbmodem* m1n1 proxy TTYs are allowed"
        )
    name = os.path.basename(norm)
    lower = name.lower()
    if len(name) <= len("cu.usbmodem"):
        raise ValueError(f"REFUSED incomplete usbmodem device {device!r}")
    if any(bad in lower for bad in ("disk", "nvme", "rdisk", "null", "zero", "mem", "kmem")):
        raise ValueError(f"REFUSED unsafe device name {device!r}")
    if os.path.islink(norm):
        resolved = os.path.realpath(norm)
        if not resolved.startswith("/dev/cu.usbmodem"):
            raise ValueError(f"REFUSED symlinked device {device!r} -> {resolved!r}")
    if os.path.exists(norm):
        st = os.stat(norm)
        if stat.S_ISBLK(st.st_mode):
            raise ValueError(f"REFUSED block device {device!r}")
    return norm

KNOWN_BUGCHECKS = {
    0x0000000A: "IRQL_NOT_LESS_OR_EQUAL",
    0x0000001A: "MEMORY_MANAGEMENT",
    0x0000001E: "KMODE_EXCEPTION_NOT_HANDLED",
    0x0000003B: "SYSTEM_SERVICE_EXCEPTION",
    0x0000003D: "INTERRUPT_EXCEPTION_NOT_HANDLED",
    0x00000050: "PAGE_FAULT_IN_NONPAGED_AREA",
    0x0000005C: "HAL_INITIALIZATION_FAILED",
    0x0000005D: "UNSUPPORTED_PROCESSOR",
    0x0000006F: "SESSION3_INITIALIZATION_FAILED",
    0x0000007B: "INACCESSIBLE_BOOT_DEVICE",
    0x0000007E: "SYSTEM_THREAD_EXCEPTION_NOT_HANDLED",
    0x0000007F: "UNEXPECTED_KERNEL_MODE_TRAP",
    0x0000009F: "DRIVER_POWER_STATE_FAILURE",
    0x000000A5: "ACPI_BIOS_ERROR",
    0x000000D1: "DRIVER_IRQL_NOT_LESS_OR_EQUAL",
    0x000000EF: "CRITICAL_PROCESS_DIED",
    0x00000101: "CLOCK_WATCHDOG_TIMEOUT",
    0x00000109: "CRITICAL_STRUCTURE_CORRUPTION",
    0x00000116: "VIDEO_TDR_FAILURE",
    0x00000124: "WHEA_UNCORRECTABLE_ERROR",
    0x00000133: "DPC_WATCHDOG_VIOLATION",
    0x00000139: "KERNEL_SECURITY_CHECK_FAILURE",
    0x0000013A: "KERNEL_MODE_HEAP_CORRUPTION",
    0x00000154: "UNEXPECTED_STORE_EXCEPTION",
    0x000001D3: "HYPERVISOR_ERROR",
    0xC000021A: "WINLOGON_FATAL_ERROR",
}

ARM64_ESR_EC_NAMES = {
    0x00: "UNKNOWN",
    0x01: "WFx_TRAP",
    0x07: "SVE_SIMD_FP_TRAP",
    0x15: "SVC_AARCH64",
    0x16: "HVC_AARCH64",
    0x17: "SMC_AARCH64",
    0x18: "MSR_MRS_SYSREG_TRAP",
    0x20: "INST_ABORT_LOWER_EL",
    0x21: "INST_ABORT_SAME_EL",
    0x22: "PC_ALIGNMENT_FAULT",
    0x24: "DATA_ABORT_LOWER_EL",
    0x25: "DATA_ABORT_SAME_EL",
    0x26: "SP_ALIGNMENT_FAULT",
    0x2F: "SERROR_INTERRUPT",
    0x3C: "BRK_AARCH64",
}

KERNEL_VA_MIN = 0xFFFF800000000000
KERNEL_CODE_VA_MIN = 0xFFFFF80000000000
KERNEL_VA_MAX = 0xFFFFFFFFFFFFF000


def is_kernel_va(addr: int) -> bool:
    return KERNEL_VA_MIN <= int(addr) <= KERNEL_VA_MAX


def is_kernel_code_va(addr: int) -> bool:
    return KERNEL_CODE_VA_MIN <= int(addr) <= KERNEL_VA_MAX and (int(addr) & 3) == 0


def decode_esr_el2(esr: int) -> dict[str, Any]:
    ec = (esr >> 26) & 0x3F
    il = (esr >> 25) & 1
    iss = esr & 0x1FFFFFF
    return {
        "raw": esr,
        "hex": f"0x{esr:016x}",
        "ec": ec,
        "ec_name": ARM64_ESR_EC_NAMES.get(ec, f"EC_0x{ec:02x}"),
        "il": il,
        "iss": iss,
    }


def resolve_fb_geometry(
    *,
    fb_addr_arg: str | None = None,
    width_arg: int | None = None,
    height_arg: int | None = None,
    stride_arg: int | None = None,
    ba: Any = None,
    profile: str | None = None,
) -> tuple[int, int, int, int]:
    """Resolve framebuffer (fb_base, width, height, stride) from live boot_args, SoC profile, or overrides."""
    video = getattr(ba, "video", None) if ba is not None else None
    live_base = getattr(video, "base", None) if video is not None else None
    live_w = getattr(video, "width", None) if video is not None else None
    live_h = getattr(video, "height", None) if video is not None else None
    live_stride = getattr(video, "stride", None) if video is not None else None

    if profile is not None:
        pkey = re.sub(r"[^a-z0-9]+", "_", str(profile).strip().lower()).strip("_")
        if pkey not in KNOWN_DISPLAY_PROFILES:
            raise ValueError(
                f"Unknown display profile {profile!r}; expected one of {sorted(KNOWN_DISPLAY_PROFILES)}"
            )
        def_base, def_w, def_h, def_stride = KNOWN_DISPLAY_PROFILES[pkey]
    else:
        def_base, def_w, def_h, def_stride = (
            DEFAULT_FB_ADDR,
            DEFAULT_FB_WIDTH,
            DEFAULT_FB_HEIGHT,
            DEFAULT_FB_STRIDE,
        )

    if fb_addr_arg is not None:
        fb_base = int(fb_addr_arg, 0)
    elif isinstance(live_base, int) and live_base > 0:
        fb_base = live_base
    else:
        fb_base = def_base

    if width_arg is not None:
        w = int(width_arg)
    elif isinstance(live_w, int) and live_w > 0:
        w = live_w
    else:
        w = def_w

    if height_arg is not None:
        h = int(height_arg)
    elif isinstance(live_h, int) and live_h > 0:
        h = live_h
    else:
        h = def_h

    if stride_arg is not None:
        stride = int(stride_arg)
    elif width_arg is not None:
        stride = int(w) * 4
    elif isinstance(live_stride, int) and live_stride >= int(w) * 4:
        stride = int(live_stride)
    else:
        stride = def_stride if int(w) == def_w else int(w) * 4

    return int(fb_base), int(w), int(h), int(stride)


def parse_exc_info(raw: bytes) -> dict[str, Any]:
    """Parse m1n1 `struct exc_info` (46 x u64 = 368 B) into structured ARM64 register state."""
    if len(raw) < EXC_INFO_SIZE:
        raise ValueError(f"exc_info buffer too short: {len(raw)} < {EXC_INFO_SIZE}")
    vals = struct.unpack_from("<46Q", raw, 0)
    regs_x = list(vals[0:31])
    return {
        "x": {f"X{i}": regs_x[i] for i in range(31)},
        "x_hex": {f"X{i}": f"0x{regs_x[i]:016x}" for i in range(31)},
        "spsr": vals[32],
        "spsr_hex": f"0x{vals[32]:016x}",
        "elr": vals[33],
        "elr_hex": f"0x{vals[33]:016x}",
        "esr": vals[34],
        "esr_hex": f"0x{vals[34]:016x}",
        "far": vals[35],
        "far_hex": f"0x{vals[35]:016x}",
        "afsr1": vals[36],
        "sp_el0": vals[37],
        "sp_el0_hex": f"0x{vals[37]:016x}",
        "sp_el1": vals[38],
        "sp_el1_hex": f"0x{vals[38]:016x}",
        "sp_el2": vals[39],
        "sp_el2_hex": f"0x{vals[39]:016x}",
        "cpu_id": vals[40],
        "mpidr": vals[41],
        "mpidr_hex": f"0x{vals[41]:016x}",
        "elr_phys": vals[42],
        "far_phys": vals[43],
        "sp_phys": vals[44],
        "extra": vals[45],
    }


def register_exc_handlers(iface: Any, START: Any, EXC: Any) -> list[dict[str, Any]]:
    """Register (START.HV, 1..7) and (START.EXCEPTION/EXCEPTION_LOWER, 0..3) handlers before nop().

    Handlers ONLY record `(reason, code, info_ptr)` without issuing nested proxy requests while
    an outer `iface.reply(...)` is in flight; callers read `ExcInfo` safely after `nop()` or
    `wait_and_handle_boot()` completes.
    """
    events: list[dict[str, Any]] = []

    def _on_boot_event(reason: Any, code: Any, info_ptr: int) -> None:
        events.append(
            {
                "reason": int(reason),
                "reason_name": getattr(reason, "name", str(reason)),
                "code": int(code),
                "code_name": getattr(code, "name", str(code)),
                "info_ptr": int(info_ptr),
            }
        )

    for hv_code in range(1, 8):
        iface.set_handler(START.HV, hv_code, _on_boot_event)
    for reason in (START.EXCEPTION, START.EXCEPTION_LOWER):
        for exc_code in range(0, 4):
            try:
                key_code = EXC(exc_code)
            except Exception:
                key_code = exc_code
            iface.set_handler(reason, key_code, _on_boot_event)
    return events


def read_latest_exc_info(
    iface: Any, events: list[dict[str, Any]], start_index: int = 0
) -> dict[str, Any] | None:
    """Read and parse `struct exc_info` from the most recent captured HV/exception event."""
    for ev in reversed(events[start_index:]):
        ptr = int(ev.get("info_ptr", 0))
        if ptr:
            try:
                raw = iface.readmem(ptr, EXC_INFO_SIZE)
                if raw and len(raw) >= EXC_INFO_SIZE:
                    info = parse_exc_info(raw)
                    info["event"] = dict(ev)
                    return info
            except Exception:
                continue
    return None


def _read_gva_cstr(
    read_gva_fn: Callable[[int, int], bytes | None], va: int, max_len: int = 128
) -> str | None:
    """Page-boundary-safe read of a NUL-terminated ASCII string from guest virtual memory."""
    buf = bytearray()
    cur = va
    rem = max_len
    while rem > 0:
        page_rem = 0x1000 - (cur & 0xFFF)
        take = min(rem, page_rem)
        chunk = read_gva_fn(cur, take)
        if not chunk:
            break
        nul = chunk.find(b"\x00")
        if nul != -1:
            buf.extend(chunk[:nul])
            return buf.decode("ascii", errors="ignore")
        buf.extend(chunk)
        cur += len(chunk)
        rem -= len(chunk)
        if len(chunk) < take:
            break
    if buf:
        return buf.decode("ascii", errors="ignore")
    return None


def find_pe_exports(
    read_gva_fn: Callable[[int, int], bytes | None],
    image_base: int,
    target_names: list[str] | tuple[str, ...],
    pe_off: int | None = None,
) -> dict[str, Any] | None:
    """Parse PE32+ Export Directory (OptionalHeader + 0x70) and resolve target export VAs."""
    if not is_kernel_va(image_base) or not target_names:
        return None
    if pe_off is None:
        dos = read_gva_fn(image_base, 0x40)
        if not dos or len(dos) < 0x40 or dos[:2] != b"MZ":
            return None
        pe_off = struct.unpack_from("<I", dos, 0x3C)[0]
        if not (0x40 <= pe_off < 0x400):
            return None

    pe_sig = read_gva_fn(image_base + pe_off, 4)
    if not pe_sig or pe_sig != b"PE\x00\x00":
        return None

    opt_hdr = read_gva_fn(image_base + pe_off + 24, 0x80)
    if not opt_hdr or len(opt_hdr) < 0x78:
        return None
    magic = struct.unpack_from("<H", opt_hdr, 0)[0]
    if magic != 0x20B:  # PE32+
        return None
    num_dirs = struct.unpack_from("<I", opt_hdr, 0x6C)[0]
    if num_dirs < 1:
        return None
    # DataDirectory[0] = IMAGE_DIRECTORY_ENTRY_EXPORT at OptionalHeader + 0x70
    export_rva, export_size = struct.unpack_from("<II", opt_hdr, 0x70)
    if export_rva == 0 or export_size < 40:
        return None

    exp_dir = read_gva_fn(image_base + export_rva, 40)
    if not exp_dir or len(exp_dir) < 40:
        return None
    name_rva = struct.unpack_from("<I", exp_dir, 0x0C)[0]
    num_funcs = struct.unpack_from("<I", exp_dir, 0x14)[0]
    num_names = struct.unpack_from("<I", exp_dir, 0x18)[0]
    addr_funcs_rva = struct.unpack_from("<I", exp_dir, 0x1C)[0]
    addr_names_rva = struct.unpack_from("<I", exp_dir, 0x20)[0]
    addr_ords_rva = struct.unpack_from("<I", exp_dir, 0x24)[0]
    if (
        num_names == 0
        or num_funcs == 0
        or num_names > 65536
        or num_funcs > 65536
        or addr_funcs_rva == 0
        or addr_names_rva == 0
        or addr_ords_rva == 0
    ):
        return None

    dll_name = _read_gva_cstr(read_gva_fn, image_base + name_rva, 64) if name_rva else None

    def _read_name_at(idx: int) -> str | None:
        raw_rva = read_gva_fn(image_base + addr_names_rva + idx * 4, 4)
        if not raw_rva or len(raw_rva) < 4:
            return None
        rva = struct.unpack_from("<I", raw_rva, 0)[0]
        if not rva:
            return None
        return _read_gva_cstr(read_gva_fn, image_base + rva, 128)

    def _resolve_ordinal_index(idx: int) -> int | None:
        raw_ord = read_gva_fn(image_base + addr_ords_rva + idx * 2, 2)
        if not raw_ord or len(raw_ord) < 2:
            return None
        ordinal = struct.unpack_from("<H", raw_ord, 0)[0]
        if ordinal >= num_funcs:
            return None
        raw_fn = read_gva_fn(image_base + addr_funcs_rva + ordinal * 4, 4)
        if not raw_fn or len(raw_fn) < 4:
            return None
        fn_rva = struct.unpack_from("<I", raw_fn, 0)[0]
        if not fn_rva:
            return None
        return image_base + fn_rva

    resolved: dict[str, int] = {}
    for target in target_names:
        lo, hi = 0, num_names - 1
        found_idx: int | None = None
        while lo <= hi:
            mid = (lo + hi) // 2
            cur_name = _read_name_at(mid)
            if cur_name is None:
                break
            if cur_name == target:
                found_idx = mid
                break
            if cur_name < target:
                lo = mid + 1
            else:
                hi = mid - 1
        if found_idx is None and num_names <= 256:
            # Fallback linear scan for small/unsorted export tables
            for idx in range(num_names):
                if _read_name_at(idx) == target:
                    found_idx = idx
                    break
        if found_idx is not None:
            sym_va = _resolve_ordinal_index(found_idx)
            if sym_va is not None:
                resolved[target] = sym_va

    return {
        "image_base": image_base,
        "image_base_hex": f"0x{image_base:016x}",
        "dll_name": dll_name,
        "export_rva": export_rva,
        "export_size": export_size,
        "num_names": num_names,
        "exports": resolved,
    }


def inspect_ki_bugcheck_data(
    read_gva_fn: Callable[[int, int], bytes | None],
    ki_va: int,
    *,
    ntoskrnl_base: int | None = None,
    dll_name: str | None = None,
) -> dict[str, Any] | None:
    """Read authoritative `ULONG_PTR KiBugCheckData[5]` (Code, P1, P2, P3, P4) from ntoskrnl."""
    if not is_kernel_va(ki_va):
        return None
    raw = read_gva_fn(ki_va, 40)
    if not raw or len(raw) < 40:
        return None
    code, p1, p2, p3, p4 = struct.unpack_from("<5Q", raw, 0)
    bc_name = KNOWN_BUGCHECKS.get(code, f"BUGCHECK_0x{code:08x}") if code else None
    return {
        "va": f"0x{ki_va:016x}",
        "ntoskrnl_base": f"0x{ntoskrnl_base:016x}" if ntoskrnl_base else None,
        "ntoskrnl_dll_name": dll_name,
        "active": code != 0,
        "code": code,
        "code_hex": f"0x{code:08x}",
        "name": bc_name,
        "p1": f"0x{p1:016x}",
        "p2": f"0x{p2:016x}",
        "p3": f"0x{p3:016x}",
        "p4": f"0x{p4:016x}",
        "params": [f"0x{p1:016x}", f"0x{p2:016x}", f"0x{p3:016x}", f"0x{p4:016x}"],
    }


def inspect_ps_loaded_module_list(
    read_gva_fn: Callable[[int, int], bytes | None],
    list_head_va: int,
    max_modules: int = 64,
) -> dict[str, Any] | None:
    """Walk Windows ARM64 `PsLoadedModuleList` (`KLDR_DATA_TABLE_ENTRY` InLoadOrderLinks)."""
    if not is_kernel_va(list_head_va):
        return None
    head = read_gva_fn(list_head_va, 16)
    if not head or len(head) < 16:
        return None
    flink, blink = struct.unpack_from("<QQ", head, 0)
    modules: list[dict[str, Any]] = []
    visited: set[int] = {list_head_va}
    cur = flink
    for _ in range(max_modules):
        if not is_kernel_va(cur) or cur in visited:
            break
        visited.add(cur)
        entry = read_gva_fn(cur, 0x68)
        if not entry or len(entry) < 0x68:
            break
        nxt = struct.unpack_from("<Q", entry, 0x00)[0]
        dll_base = struct.unpack_from("<Q", entry, 0x30)[0]
        entry_pt = struct.unpack_from("<Q", entry, 0x38)[0]
        size_of_img = struct.unpack_from("<I", entry, 0x40)[0]
        # UNICODE_STRING BaseDllName (+0x58) and FullDllName (+0x48)
        mod_name: str | None = None
        for u_off in (0x58, 0x48):
            u_len = struct.unpack_from("<H", entry, u_off)[0]
            u_buf = struct.unpack_from("<Q", entry, u_off + 8)[0]
            if 2 <= u_len <= 512 and is_kernel_va(u_buf):
                raw_name = read_gva_fn(u_buf, min(u_len, 256))
                if raw_name:
                    decoded = raw_name.decode("utf-16le", errors="ignore").rstrip("\x00").strip()
                    if decoded:
                        mod_name = decoded.rsplit("\\", 1)[-1]
                        break
        if is_kernel_va(dll_base) and size_of_img > 0:
            modules.append(
                {
                    "name": mod_name or f"unknown@0x{dll_base:x}",
                    "dll_base": dll_base,
                    "dll_base_hex": f"0x{dll_base:016x}",
                    "size_of_image": size_of_img,
                    "entry_point_hex": f"0x{entry_pt:016x}" if entry_pt else None,
                }
            )
        cur = nxt
    return {
        "va": f"0x{list_head_va:016x}",
        "flink": f"0x{flink:016x}",
        "blink": f"0x{blink:016x}",
        "count": len(modules),
        "modules": modules,
    }


def locate_ntoskrnl_exports(
    read_gva_fn: Callable[[int, int], bytes | None],
    regs: dict[str, int],
    *,
    elr_pe: dict[str, Any] | None = None,
    frames: list[dict[str, Any]] | None = None,
    pe_cache: dict[int, dict[str, Any] | None] | None = None,
) -> dict[str, Any] | None:
    """Locate `ntoskrnl.exe` in guest RAM and parse `KiBugCheckData` & `PsLoadedModuleList`."""
    candidates: list[int] = []
    seen: set[int] = set()

    def _add_base(base: int | None) -> None:
        if isinstance(base, int) and is_kernel_va(base) and base not in seen:
            seen.add(base)
            candidates.append(base)

    if elr_pe and isinstance(elr_pe.get("base"), int):
        _add_base(elr_pe["base"])

    # VBAR_EL12 always points into ntoskrnl.exe (KiArm64ExceptionVectors) even when a driver faults!
    vbar = int(regs.get("VBAR_EL12", 0))
    if is_kernel_va(vbar):
        vbar_pe = find_pe_image_for_va(read_gva_fn, vbar, max_pages=4096, cache=pe_cache)
        if vbar_pe and isinstance(vbar_pe.get("base"), int):
            _add_base(vbar_pe["base"])

    if frames:
        for fr in frames:
            ib = fr.get("image_base")
            if isinstance(ib, str):
                try:
                    _add_base(int(ib, 16))
                except ValueError:
                    pass

    if pe_cache:
        for base, info in pe_cache.items():
            if info is not None:
                _add_base(base)

    for base in candidates:
        exp = find_pe_exports(
            read_gva_fn, base, ("KiBugCheckData", "PsLoadedModuleList")
        )
        if exp and (exp["exports"].get("KiBugCheckData") or exp["exports"].get("PsLoadedModuleList")):
            return exp
    return None


def _extract_pe_pdb_name(
    read_gva_fn: Callable[[int, int], bytes | None], image_base: int, pe_off: int
) -> str | None:
    """Best-effort extraction of PE module/PDB name from PE32+ Debug Directory (read-only)."""
    opt_hdr = read_gva_fn(image_base + pe_off + 24, 0xF0)
    if not opt_hdr or len(opt_hdr) < 0xA8:
        return None
    magic = struct.unpack_from("<H", opt_hdr, 0)[0]
    if magic != 0x20B:  # PE32+
        return None
    # DataDirectory[6] = IMAGE_DIRECTORY_ENTRY_DEBUG at offset 0x70 + 6*8 = 0xA0 in OptionalHeader
    dbg_rva, dbg_size = struct.unpack_from("<II", opt_hdr, 0xA0)
    if not dbg_rva or dbg_size < 28 or dbg_size > 0x4000:
        return None
    dbg_bytes = read_gva_fn(image_base + dbg_rva, min(dbg_size, 28 * 8))
    if not dbg_bytes:
        return None
    for off in range(0, len(dbg_bytes) - 27, 28):
        dbg_type = struct.unpack_from("<I", dbg_bytes, off + 12)[0]
        raw_size = struct.unpack_from("<I", dbg_bytes, off + 16)[0]
        addr_raw = struct.unpack_from("<I", dbg_bytes, off + 20)[0]
        if dbg_type == 2 and addr_raw and 24 < raw_size < 512:  # IMAGE_DEBUG_TYPE_CODEVIEW
            cv = read_gva_fn(image_base + addr_raw, min(raw_size, 256))
            if cv and cv[:4] == b"RSDS" and len(cv) > 24:
                pdb_raw = cv[24:].split(b"\x00", 1)[0]
                pdb = pdb_raw.decode("ascii", errors="ignore").strip()
                if pdb:
                    return pdb.rsplit("\\", 1)[-1]
    return None


def find_pe_image_for_va(
    read_gva_fn: Callable[[int, int], bytes | None],
    va: int,
    max_pages: int = 4096,
    cache: dict[int, dict[str, Any] | None] | None = None,
) -> dict[str, Any] | None:
    """Locate the PE32+ image containing `va` by scanning backwards in 4 KiB steps."""
    if not is_kernel_va(va):
        return None
    page = va & ~0xFFF
    if cache is not None:
        for base, info in cache.items():
            if info is not None and base <= va < base + info["size_of_image"]:
                return {**info, "rva": va - base}
    for step in range(max_pages):
        cand = page - step * 0x1000
        if cand < KERNEL_VA_MIN:
            break
        hdr = read_gva_fn(cand, 0x40)
        if not hdr or len(hdr) < 0x40 or hdr[:2] != b"MZ":
            continue
        pe_off = struct.unpack_from("<I", hdr, 0x3C)[0]
        if not (0x40 <= pe_off < 0x400):
            continue
        pe = read_gva_fn(cand + pe_off, 0x58)
        if not pe or len(pe) < 4 or pe[:4] != b"PE\x00\x00":
            continue
        size_of_image = 0x1000000
        if len(pe) >= 0x54:
            soi = struct.unpack_from("<I", pe, 0x50)[0]
            if 0x1000 <= soi <= 0x10000000:
                size_of_image = soi
        pdb = _extract_pe_pdb_name(read_gva_fn, cand, pe_off)
        info = {
            "base": cand,
            "base_hex": f"0x{cand:016x}",
            "size_of_image": size_of_image,
            "pdb": pdb,
            "rva": va - cand,
        }
        if cache is not None:
            cache[cand] = info
        return info
    return None


def inspect_kpcr(
    read_gva_fn: Callable[[int, int], bytes | None], tpidr_el1: int
) -> dict[str, Any]:
    """Read-only inspection of Windows ARM64 KPCR / KPRCB via TPIDR_EL1."""
    result: dict[str, Any] = {
        "tpidr_el1": tpidr_el1,
        "tpidr_el1_hex": f"0x{tpidr_el1:016x}",
        "valid_kernel_va": is_kernel_va(tpidr_el1),
        "mapped": False,
        "self_ptr": None,
        "current_prcb": None,
        "current_thread": None,
        "idle_thread": None,
        "kpcr_bugcheck_hits": [],
    }
    if not result["valid_kernel_va"]:
        return result

    raw = read_gva_fn(tpidr_el1, 0x200)
    if not raw or len(raw) < 0x100:
        return result

    result["mapped"] = True
    qwords = struct.unpack_from(f"<{len(raw) // 8}Q", raw, 0)
    # Windows ARM64 KPCR layout:
    #   +0x18 Self (points to KPCR) or +0x20 CurrentPrcb (points to KPCR+0x80 or KPCR+0x800)
    #   KPRCB typically begins at +0x80 or +0x800; CurrentThread/NextThread/IdleThread are kernel ptrs
    for idx, val in enumerate(qwords[:16]):
        if val == tpidr_el1:
            result["self_ptr"] = f"0x{val:016x} (KPCR+0x{idx * 8:02x})"
        elif tpidr_el1 < val <= tpidr_el1 + 0x1000 and (val & 0xF) == 0 and result["current_prcb"] is None:
            result["current_prcb"] = f"0x{val:016x} (KPCR+0x{idx * 8:02x})"

    # Inspect standard Windows ARM64 KPRCB thread pointers (+0x88 CurrentThread, +0x98 IdleThread)
    if len(qwords) > 19:
        if is_kernel_va(qwords[17]):
            result["current_thread"] = f"0x{qwords[17]:016x}"
        if is_kernel_va(qwords[19]):
            result["idle_thread"] = f"0x{qwords[19]:016x}"

    for idx, val in enumerate(qwords):
        if val in KNOWN_BUGCHECKS:
            result["kpcr_bugcheck_hits"].append(
                {
                    "offset": idx * 8,
                    "code": val,
                    "code_hex": f"0x{val:08x}",
                    "name": KNOWN_BUGCHECKS[val],
                }
            )
    return result


def _walk_fp_chain_from(
    read_gva_fn: Callable[[int, int], bytes | None],
    start_fp: int,
    max_frames: int = 32,
) -> list[tuple[int, int]]:
    """Follow ARM64 frame pointer records ([x29]=prev_fp, [x29+8]=lr) without cycles."""
    chain: list[tuple[int, int]] = []
    visited: set[int] = set()
    cur_fp = start_fp
    for _ in range(max_frames):
        if not is_kernel_va(cur_fp) or (cur_fp & 0x7) != 0 or cur_fp in visited:
            break
        visited.add(cur_fp)
        rec = read_gva_fn(cur_fp, 16)
        if not rec or len(rec) < 16:
            break
        prev_fp, lr = struct.unpack_from("<QQ", rec, 0)
        if not is_kernel_code_va(lr):
            break
        chain.append((cur_fp, lr))
        if prev_fp == 0:
            break
        # Stack grows down, so caller frame pointer must be higher within reasonable kernel stack span
        if not (cur_fp < prev_fp <= cur_fp + 0x40000):
            break
        cur_fp = prev_fp
    return chain


def walk_arm64_frame_pointers(
    read_gva_fn: Callable[[int, int], bytes | None],
    sp: int,
    x29: int | None = None,
    stack_bytes: bytes | None = None,
    max_frames: int = 32,
    pe_cache: dict[int, dict[str, Any] | None] | None = None,
) -> list[dict[str, Any]]:
    """Walk ARM64 frame pointers (x29), auto-discovering the deepest valid chain from SP_EL1 if x29 is omitted."""
    best_chain: list[tuple[int, int]] = []
    if x29 is not None and is_kernel_va(x29):
        best_chain = _walk_fp_chain_from(read_gva_fn, x29, max_frames=max_frames)
    elif is_kernel_va(sp):
        if stack_bytes is None:
            stack_bytes = read_gva_fn(sp, 0x1000)
        if stack_bytes and len(stack_bytes) >= 16:
            # Candidate frame records directly on stack (16-byte aligned offsets) or saved x29 pointers
            checked_fps: set[int] = set()
            for off in range(0, len(stack_bytes) - 15, 8):
                val0, val1 = struct.unpack_from("<QQ", stack_bytes, off)
                cand_a = sp + off
                if (
                    cand_a not in checked_fps
                    and cand_a < val0 <= cand_a + 0x40000
                    and is_kernel_code_va(val1)
                ):
                    checked_fps.add(cand_a)
                    ch = _walk_fp_chain_from(read_gva_fn, cand_a, max_frames=max_frames)
                    if len(ch) > len(best_chain):
                        best_chain = ch
                if (
                    val0 not in checked_fps
                    and sp <= val0 <= sp + 0x40000
                    and (val0 & 0x7) == 0
                ):
                    checked_fps.add(val0)
                    ch = _walk_fp_chain_from(read_gva_fn, val0, max_frames=max_frames)
                    if len(ch) > len(best_chain):
                        best_chain = ch

    frames: list[dict[str, Any]] = []
    cache = pe_cache if pe_cache is not None else {}
    for idx, (fp_addr, lr_addr) in enumerate(best_chain):
        pe_info = find_pe_image_for_va(read_gva_fn, lr_addr, max_pages=2048, cache=cache)
        frames.append(
            {
                "index": idx,
                "fp": fp_addr,
                "fp_hex": f"0x{fp_addr:016x}",
                "lr": lr_addr,
                "lr_hex": f"0x{lr_addr:016x}",
                "module": pe_info["pdb"] if pe_info and pe_info.get("pdb") else None,
                "image_base": pe_info["base_hex"] if pe_info else None,
                "rva": f"+0x{pe_info['rva']:x}" if pe_info else None,
            }
        )
    return frames


def scan_stack_bugchecks(stack_bytes: bytes, sp: int) -> dict[str, Any]:
    """Scan SP_EL1 stack window for known Windows BugCheck codes and driver/stop strings."""
    bugchecks: list[dict[str, Any]] = []
    if len(stack_bytes) >= 8:
        qwords = struct.unpack_from(f"<{len(stack_bytes) // 8}Q", stack_bytes, 0)
        for i, v in enumerate(qwords):
            code = v if v in KNOWN_BUGCHECKS else ((v & 0xFFFFFFFF) if (v >> 32) == 0 and (v & 0xFFFFFFFF) in KNOWN_BUGCHECKS else None)
            if code is not None:
                params = [
                    f"0x{qwords[i + j]:016x}"
                    for j in range(1, 5)
                    if i + j < len(qwords)
                ]
                bugchecks.append(
                    {
                        "stack_offset": i * 8,
                        "stack_va": f"0x{sp + i * 8:016x}",
                        "code": code,
                        "code_hex": f"0x{code:08x}",
                        "name": KNOWN_BUGCHECKS[code],
                        "params": params,
                    }
                )

    # Extract printable ASCII & UTF-16LE driver/kernel hints (.sys, ntoskrnl, BUGCODE)
    strings_found: list[str] = []
    seen: set[str] = set()
    for m in re.finditer(rb"[A-Za-z0-9_\\.-]{4,64}\.(?:sys|exe|dll)", stack_bytes, re.IGNORECASE):
        s = m.group(0).decode("ascii", errors="ignore")
        if s.lower() not in seen:
            seen.add(s.lower())
            strings_found.append(s)
    try:
        utf16_text = stack_bytes.decode("utf-16le", errors="ignore")
        for m in re.finditer(r"[A-Za-z0-9_\\.-]{4,64}\.(?:sys|exe|dll)", utf16_text, re.IGNORECASE):
            s = m.group(0)
            if s.lower() not in seen:
                seen.add(s.lower())
                strings_found.append(s)
    except Exception:
        pass

    return {"bugchecks": bugchecks, "module_strings": strings_found[:16]}


def run_crash_triage(
    regs: dict[str, int],
    read_gva_fn: Callable[[int, int], bytes | None],
    x29: int | None = None,
    exc_info: dict[str, Any] | None = None,
    cpus: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """Run strictly read-only ARM64 Windows kernel crash triage and return structured summary."""
    elr = int(regs.get("ELR_EL2", exc_info["elr"] if exc_info else 0))
    sp = int(regs.get("SP_EL1", exc_info["sp_el1"] if exc_info else 0))
    tpidr = int(regs.get("TPIDR_EL1", 0))
    esr = int(regs.get("ESR_EL2", exc_info["esr"] if exc_info else 0))
    far = int(regs.get("FAR_EL2", exc_info["far"] if exc_info else 0))
    spsr = int(regs.get("SPSR_EL2", exc_info["spsr"] if exc_info else 0))

    effective_x29 = x29
    if effective_x29 is None and exc_info is not None:
        cand_x29 = exc_info.get("x", {}).get("X29")
        if isinstance(cand_x29, int) and is_kernel_va(cand_x29):
            effective_x29 = cand_x29

    pe_cache: dict[int, dict[str, Any] | None] = {}
    elr_pe = find_pe_image_for_va(read_gva_fn, elr, max_pages=4096, cache=pe_cache)
    kpcr = inspect_kpcr(read_gva_fn, tpidr)

    stack_bytes = read_gva_fn(sp, 0x1000) if is_kernel_va(sp) else None
    stack_scan = scan_stack_bugchecks(stack_bytes, sp) if stack_bytes else {"bugchecks": [], "module_strings": []}
    frames = walk_arm64_frame_pointers(
        read_gva_fn, sp=sp, x29=effective_x29, stack_bytes=stack_bytes, max_frames=32, pe_cache=pe_cache
    )

    nt_exports = locate_ntoskrnl_exports(
        read_gva_fn, regs, elr_pe=elr_pe, frames=frames, pe_cache=pe_cache
    )
    ki_bugcheck_data: dict[str, Any] | None = None
    ps_loaded_modules: dict[str, Any] | None = None
    if nt_exports:
        ki_va = nt_exports["exports"].get("KiBugCheckData")
        if ki_va:
            ki_bugcheck_data = inspect_ki_bugcheck_data(
                read_gva_fn,
                ki_va,
                ntoskrnl_base=nt_exports["image_base"],
                dll_name=nt_exports.get("dll_name"),
            )
        ps_va = nt_exports["exports"].get("PsLoadedModuleList")
        if ps_va:
            ps_loaded_modules = inspect_ps_loaded_module_list(read_gva_fn, ps_va)

    all_bugchecks: list[dict[str, Any]] = []
    if ki_bugcheck_data and ki_bugcheck_data.get("active"):
        all_bugchecks.append(
            {
                "source": "KiBugCheckData",
                "va": ki_bugcheck_data["va"],
                "code": ki_bugcheck_data["code"],
                "code_hex": ki_bugcheck_data["code_hex"],
                "name": ki_bugcheck_data["name"],
                "params": list(ki_bugcheck_data["params"]),
            }
        )
    for hit in stack_scan["bugchecks"]:
        if not any(b["code"] == hit["code"] for b in all_bugchecks):
            all_bugchecks.append(hit)
    for hit in kpcr["kpcr_bugcheck_hits"]:
        if not any(b["code"] == hit["code"] for b in all_bugchecks):
            all_bugchecks.append(hit)

    primary_bc = all_bugchecks[0] if all_bugchecks else None
    out: dict[str, Any] = {
        "schema": "asiwin.crash_triage/1",
        "read_only": True,
        "registers": {k: f"0x{int(v):016x}" for k, v in regs.items()},
        "elr_el2": f"0x{elr:016x}",
        "spsr_el2": f"0x{spsr:016x}",
        "far_el2": f"0x{far:016x}",
        "sp_el1": f"0x{sp:016x}",
        "esr_decoded": decode_esr_el2(esr),
        "exc_info": exc_info,
        "faulting_image": elr_pe,
        "kpcr": kpcr,
        "ki_bugcheck_data": ki_bugcheck_data,
        "ps_loaded_module_list": ps_loaded_modules,
        "primary_bugcheck": primary_bc,
        "bugchecks": all_bugchecks,
        "module_strings": stack_scan["module_strings"],
        "backtrace": frames,
    }
    if cpus is not None:
        out["cpus"] = cpus
    return out


def format_crash_triage(summary: dict[str, Any]) -> str:
    """Format a structured crash triage summary into clean human-readable text."""
    lines = ["=== AsiWin ARM64 Kernel Crash Triage (Read-Only) ==="]
    esr = summary["esr_decoded"]
    lines.append(
        f"ELR_EL2   : {summary['elr_el2']} | SPSR_EL2: {summary['spsr_el2']}"
    )
    lines.append(
        f"ESR_EL2   : {esr['hex']} (EC=0x{esr['ec']:02x} {esr['ec_name']}, IL={esr['il']}, ISS=0x{esr['iss']:07x})"
    )
    lines.append(
        f"FAR_EL2   : {summary['far_el2']} | SP_EL1  : {summary['sp_el1']}"
    )

    exc = summary.get("exc_info")
    if exc:
        ev = exc.get("event") or {}
        lines.append(
            f"ExcInfo   : cpu={exc.get('cpu_id')} mpidr={exc.get('mpidr_hex')} "
            f"SP_EL0={exc.get('sp_el0_hex')} SP_EL1={exc.get('sp_el1_hex')} "
            f"event={ev.get('reason_name', '?')}:{ev.get('code', '?')}"
        )
        xh = exc.get("x_hex") or {}
        if xh:
            lines.append(
                f"  X0={xh.get('X0')} X1={xh.get('X1')} X2={xh.get('X2')} X3={xh.get('X3')}"
            )
            lines.append(
                f"  X29={xh.get('X29')} X30={xh.get('X30')}"
            )

    fi = summary.get("faulting_image")
    if fi:
        mod = fi.get("pdb") or "<unknown-pe>"
        lines.append(f"Image     : {mod} @ {fi['base_hex']} (ELR +0x{fi['rva']:x})")
    else:
        lines.append("Image     : <not resolved>")

    kpcr = summary["kpcr"]
    lines.append(
        f"TPIDR_EL1 : {kpcr['tpidr_el1_hex']} (kernel_va={kpcr['valid_kernel_va']}, "
        f"mapped={kpcr['mapped']}, thread={kpcr.get('current_thread') or 'n/a'})"
    )

    kbd = summary.get("ki_bugcheck_data")
    if kbd:
        lines.append(
            f"KiBugCheck: @ {kbd['va']} active={kbd['active']} "
            f"Code={kbd['code_hex']} ({kbd['name'] or 'NONE'}) "
            f"P1={kbd['p1']} P2={kbd['p2']} P3={kbd['p3']} P4={kbd['p4']}"
        )

    bc = summary.get("primary_bugcheck")
    if bc:
        params = ", ".join(bc.get("params", [])) or "n/a"
        src_note = f" [{bc['source']}]" if bc.get("source") else ""
        lines.append(f"BugCheck  : {bc['code_hex']} ({bc['name']}){src_note} params=[{params}]")
    else:
        lines.append("BugCheck  : none detected in KiBugCheckData / top 4 KiB stack / KPCR")

    psml = summary.get("ps_loaded_module_list")
    if psml:
        mod_names = [m["name"] for m in psml.get("modules", [])[:12]]
        suffix = f" (+{psml['count'] - len(mod_names)} more)" if psml["count"] > len(mod_names) else ""
        lines.append(
            f"PsModules : {psml['count']} loaded @ {psml['va']}: {', '.join(mod_names)}{suffix}"
        )

    if summary.get("module_strings"):
        lines.append(f"Modules   : {', '.join(summary['module_strings'])}")

    bt = summary.get("backtrace", [])
    lines.append(f"Backtrace : {len(bt)} ARM64 x29 frame(s)")
    for fr in bt:
        loc = ""
        if fr.get("image_base"):
            mod = fr.get("module") or fr["image_base"]
            loc = f"  ({mod} {fr['rva']})"
        lines.append(f"  #{fr['index']:02d} FP={fr['fp_hex']} LR={fr['lr_hex']}{loc}")

    cpus = summary.get("cpus")
    if cpus:
        active = [c for c in cpus if c.get("active")]
        lines.append(f"All-CPUs  : {len(active)}/{len(cpus)} active CPU(s) captured")
        for c in active:
            c_esr = c.get("esr_decoded") or {}
            c_bt = c.get("backtrace") or []
            lines.append(
                f"  CPU#{c['cpu_id']:02d}: PC={c.get('pc_hex')} ESR={c_esr.get('hex', 'n/a')} "
                f"({c_esr.get('ec_name', '?')}) SP_EL1={c.get('sp_el1_hex')} "
                f"TPIDR={c.get('tpidr_el1_hex')} frames={len(c_bt)}"
            )

    return "\n".join(lines)


def sweep_all_cpus(
    iface: Any,
    p: Any,
    u: Any,
    *,
    cpu_count: int,
    events: list[dict[str, Any]],
    read_gva_fn: Callable[[int, int], bytes | None],
    sysreg_map: dict[str, Any],
    initial_regs: dict[str, int] | None = None,
    initial_exc_info: dict[str, Any] | None = None,
    pe_cache: dict[int, dict[str, Any] | None] | None = None,
) -> list[dict[str, Any]]:
    """Sweep active CPUs (0..cpu_count-1) via hv_switch_cpu + p.exit(2) (EXC_RET_HANDLED).

    Always attempts to switch back to the original CPU in `finally`. Falls back cleanly to
    single-CPU state if `hv_switch_cpu` fails or times out.
    """
    cache = pe_cache if pe_cache is not None else {}
    orig_cpu: int | None = None
    if initial_exc_info is not None and initial_exc_info.get("cpu_id") is not None:
        orig_cpu = int(initial_exc_info["cpu_id"])
    current_cpu: int | None = orig_cpu
    snapshots: dict[int, dict[str, Any]] = {}

    def _capture_current(cpu_id: int, regs_in: dict[str, int] | None, exc_in: dict[str, Any] | None) -> dict[str, Any]:
        cregs: dict[str, int] = dict(regs_in) if regs_in is not None else {}
        if not cregs:
            for rname, sr in sysreg_map.items():
                try:
                    cregs[rname] = int(u.mrs(sr))
                except Exception:
                    pass
        pc = int(cregs.get("ELR_EL2", exc_in["elr"] if exc_in else 0))
        esr = int(cregs.get("ESR_EL2", exc_in["esr"] if exc_in else 0))
        far = int(cregs.get("FAR_EL2", exc_in["far"] if exc_in else 0))
        sp_el1 = int(cregs.get("SP_EL1", exc_in["sp_el1"] if exc_in else 0))
        sp_el0 = int(exc_in["sp_el0"]) if exc_in else 0
        tpidr = int(cregs.get("TPIDR_EL1", 0))
        mpidr = int(exc_in["mpidr"]) if exc_in else 0
        x29_val = exc_in.get("x", {}).get("X29") if exc_in else None
        if not (isinstance(x29_val, int) and is_kernel_va(x29_val)):
            x29_val = None
        stack_bytes = read_gva_fn(sp_el1, 0x1000) if is_kernel_va(sp_el1) else None
        frames = walk_arm64_frame_pointers(
            read_gva_fn, sp=sp_el1, x29=x29_val, stack_bytes=stack_bytes, max_frames=16, pe_cache=cache
        )
        pe_img = find_pe_image_for_va(read_gva_fn, pc, max_pages=2048, cache=cache)
        return {
            "cpu_id": cpu_id,
            "active": True,
            "mpidr": mpidr,
            "mpidr_hex": f"0x{mpidr:016x}",
            "pc": pc,
            "pc_hex": f"0x{pc:016x}",
            "elr_el2": f"0x{pc:016x}",
            "esr_decoded": decode_esr_el2(esr),
            "far_el2": f"0x{far:016x}",
            "sp_el0_hex": f"0x{sp_el0:016x}",
            "sp_el1_hex": f"0x{sp_el1:016x}",
            "tpidr_el1_hex": f"0x{tpidr:016x}",
            "registers": {k: f"0x{int(v):016x}" for k, v in cregs.items()},
            "x_hex": dict(exc_in["x_hex"]) if exc_in and exc_in.get("x_hex") else None,
            "faulting_image": pe_img,
            "backtrace": frames,
        }

    def _switch_to(target_cpu: int) -> tuple[bool, dict[str, Any] | None, str | None]:
        nonlocal current_cpu
        try:
            ok = p.hv_switch_cpu(target_cpu)
        except Exception as exc:
            return False, None, f"hv_switch_cpu({target_cpu}) failed: {type(exc).__name__}: {exc}"
        if not ok:
            return False, None, None
        ev_start = len(events)
        prev_timeout = getattr(getattr(iface, "dev", None), "timeout", None)
        try:
            if getattr(iface, "dev", None) is not None:
                iface.dev.timeout = 3.0
            p.exit(2)  # EXC_RET_HANDLED -> rendezvous and enter proxy on target_cpu
            iface.wait_and_handle_boot()
        except Exception as exc:
            return False, None, f"cpu switch wait failed for CPU#{target_cpu}: {type(exc).__name__}: {exc}"
        finally:
            if prev_timeout is not None and getattr(iface, "dev", None) is not None:
                iface.dev.timeout = prev_timeout
        exc_info = read_latest_exc_info(iface, events, start_index=ev_start)
        if exc_info is not None and exc_info.get("cpu_id") is not None:
            current_cpu = int(exc_info["cpu_id"])
        else:
            current_cpu = target_cpu
        return True, exc_info, None

    if orig_cpu is not None and 0 <= orig_cpu < cpu_count:
        snapshots[orig_cpu] = _capture_current(orig_cpu, initial_regs, initial_exc_info)

    try:
        for c in range(cpu_count):
            if c in snapshots:
                continue
            switched, exc_c, err = _switch_to(c)
            if err is not None:
                snapshots[c] = {"cpu_id": c, "active": False, "error": err}
                # Abort remaining switches safely to avoid desynchronizing proxy
                break
            if not switched:
                snapshots[c] = {"cpu_id": c, "active": False}
                continue
            snapshots[c] = _capture_current(c, None, exc_c)
    finally:
        if orig_cpu is not None and current_cpu is not None and current_cpu != orig_cpu:
            try:
                _switch_to(orig_cpu)
            except Exception:
                pass

    return [snapshots[c] for c in sorted(snapshots)]


def read_gva(iface: Any, p: Any, gva: int, size: int) -> bytes | None:
    out = bytearray()
    cur = gva
    rem = size
    while rem > 0:
        page_off = cur & 0xFFF
        take = min(rem, 0x1000 - page_off)
        pa = p.hv_translate(cur, False, False)
        if not pa:
            return None
        out.extend(iface.readmem(pa, take))
        cur += take
        rem -= take
    return bytes(out)


def write_png(path: Path, width: int, height: int, rgb_rows: list[bytes]) -> None:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw_img = b"".join(b"\x00" + r for r in rgb_rows)
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw_img, 6))
    png += chunk(b"IEND", b"")
    path.write_bytes(png)


def dump_fb(
    iface: Any,
    out_png: Path,
    fb_base: int = DEFAULT_FB_ADDR,
    hw30: bool = False,
    native: bool = False,
    width: int = DEFAULT_FB_WIDTH,
    height: int = DEFAULT_FB_HEIGHT,
    stride: int = DEFAULT_FB_STRIDE,
) -> int:
    w, h = int(width), int(height)
    step = 1 if native else 2
    chunks = []
    total = int(stride) * h
    for off in range(0, total, 2 * 1024 * 1024):
        chunks.append(iface.readmem(fb_base + off, min(2 * 1024 * 1024, total - off)))
    raw = b"".join(chunks)
    rows = []
    non_black = 0
    out_w = w // step
    out_h = h // step
    for y in range(0, h, step):
        ro = y * int(stride)
        row = bytearray(out_w * 3)
        for x in range(0, w, step):
            o = ro + x * 4
            if hw30:
                px = struct.unpack_from("<I", raw, o)[0]
                r = (px >> 22) & 0xFF
                g = (px >> 12) & 0xFF
                b = (px >> 2) & 0xFF
            else:
                b, g, r = raw[o], raw[o + 1], raw[o + 2]
            if r or g or b:
                non_black += 1
            i = (x // step) * 3
            row[i] = r
            row[i + 1] = g
            row[i + 2] = b
        rows.append(bytes(row))
    write_png(out_png, out_w, out_h, rows)
    return non_black


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Read-only live Windows 11 ARM64 Kernel / BugCheck / Framebuffer inspector over m1n1 proxy."
    )
    ap.add_argument("--dev", default=DEFAULT_DEV, help="m1n1 USB-C proxy serial device (/dev/cu.usbmodem*)")
    ap.add_argument("--fb-out", default="/Volumes/w11-dev/runs/m2_win11_live.png")
    ap.add_argument(
        "--fb-addr",
        default=None,
        help=f"Framebuffer physical base address (default: live ba.video.base or 0x{DEFAULT_FB_ADDR:x} in --fb-only mode)",
    )
    ap.add_argument(
        "--profile",
        default=None,
        help="Optional fallback display profile for --fb-only mode (e.g. mac14_2, mac16_13, t8132, mac16_5, t6041)",
    )
    ap.add_argument("--width", type=int, default=None, help="Override framebuffer width (default: live ba.video.width or profile default)")
    ap.add_argument("--height", type=int, default=None, help="Override framebuffer height (default: live ba.video.height or 1664)")
    ap.add_argument("--stride", type=int, default=None, help="Override framebuffer stride in bytes (default: live ba.video.stride or 10240)")
    ap.add_argument("--hw30", action="store_true", help="Decode 30-bit x2r10g10b10 hardware panel pixels (auto-enabled on 30-bit depth)")
    ap.add_argument("--no-hw30", action="store_true", help="Force 32-bit BGRX decoding even when panel depth is 30-bit")
    ap.add_argument("--native", action="store_true", help="Save full 1:1 native Retina PNG (crisp console text)")
    ap.add_argument("--fb-only", action="store_true", help="Capture framebuffer only (skip kernel stack/PE scan)")
    ap.add_argument("--no-fb", action="store_true")
    ap.add_argument(
        "--crash-triage",
        action="store_true",
        help="Inspect ELR_EL2, SP_EL1, TPIDR_EL1 (KPCR), ntoskrnl KiBugCheckData/PsLoadedModuleList, walk ARM64 x29 frame pointers, and dump structured crash summary",
    )
    ap.add_argument(
        "--all-cpus",
        action="store_true",
        help="Sweep active CPUs (0..cpu_count-1) via hv_switch_cpu + EXC_RET_HANDLED, capturing per-CPU registers and stack traces",
    )
    ap.add_argument(
        "--cpu-count",
        type=int,
        default=None,
        help="Optional explicit CPU count for --all-cpus sweep (defaults from --profile or live boot_args)",
    )
    ap.add_argument("--x29", default=None, help="Optional explicit ARM64 frame pointer (x29) hex value for --crash-triage")
    ap.add_argument("--json", action="store_true", help="Emit JSON output in --crash-triage mode")
    ap.add_argument("--resume", action="store_true", help="Resume guest seamlessly (EXC_RET_HANDLED=2) after capture")
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_arg_parser()
    args = ap.parse_args(argv)

    dev = assert_safe_tty(args.dev)
    if not args.no_fb and os.path.normpath(str(args.fb_out)).startswith("/dev"):
        raise ValueError(f"REFUSED device path for --fb-out: {args.fb_out}")

    if str(M1N1_PROXY) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXY))
    import capstone
    from m1n1.proxy import EXC, START, M1N1Proxy, UartInterface
    from m1n1.proxyutils import ProxyUtils
    from m1n1.sysreg import (
        ELR_EL2,
        ESR_EL2,
        FAR_EL2,
        HCR_EL2,
        SCTLR_EL12,
        SP_EL1,
        SPSR_EL2,
        TPIDR_EL1,
        TTBR0_EL12,
        TTBR1_EL12,
        VBAR_EL12,
    )

    _assert_no_m1n1_setup()

    import time

    iface = UartInterface(device=dev, debug=False)
    try:
        iface.dev.timeout = 5.0
        if args.crash_triage and args.json:
            iface.tty_enable = False
        # Register HV/exception handlers BEFORE nop() so ExcInfo is captured rather than discarded!
        exc_events = register_exc_handlers(iface, START, EXC)
        for attempt in range(2):
            try:
                iface.nop()
                break
            except Exception:
                if attempt == 1:
                    raise
                while getattr(iface.dev, "in_waiting", 0) > 0:
                    iface.dev.read(iface.dev.in_waiting)
                    time.sleep(0.02)
        time.sleep(0.05)
        initial_exc_info = read_latest_exc_info(iface, exc_events)
        p = M1N1Proxy(iface, debug=False)

        if args.fb_only:
            if not args.no_fb:
                fb_base, fb_w, fb_h, fb_stride = resolve_fb_geometry(
                    fb_addr_arg=args.fb_addr,
                    width_arg=args.width,
                    height_arg=args.height,
                    stride_arg=args.stride,
                    ba=None,
                    profile=args.profile,
                )
                effective_hw30 = resolve_hw30(
                    args.hw30,
                    no_hw30_arg=args.no_hw30,
                    ba=None,
                    profile=args.profile,
                )
                out_png = Path(args.fb_out)
                out_png.parent.mkdir(parents=True, exist_ok=True)
                nb = dump_fb(
                    iface,
                    out_png,
                    fb_base=fb_base,
                    hw30=effective_hw30,
                    native=args.native,
                    width=fb_w,
                    height=fb_h,
                    stride=fb_stride,
                )
                print(
                    f"\n=== Framebuffer saved to {out_png} "
                    f"({fb_w}x{fb_h} stride={fb_stride} @ 0x{fb_base:x}, non_black={nb}, hw30={effective_hw30}, native={args.native}) ==="
                )
            if args.resume:
                try:
                    p.exit(2)
                    print("=== Guest resumed seamlessly (EXC_RET_HANDLED=2) ===")
                except Exception as exc:
                    print(f"=== Resume note: {exc} ===")
            return 0

        # CRITICAL SAFETY: explicit m1n1_heap=4 MiB prevents overwriting live M4 guest RAM!
        u = ProxyUtils(p, heap_size=INSPECT_HEAP_SIZE, m1n1_heap=INSPECT_M1N1_HEAP)
        _assert_no_m1n1_setup()

        sysreg_list = [
            ("ELR_EL2", ELR_EL2),
            ("SPSR_EL2", SPSR_EL2),
            ("ESR_EL2", ESR_EL2),
            ("FAR_EL2", FAR_EL2),
            ("HCR_EL2", HCR_EL2),
            ("SCTLR_EL12", SCTLR_EL12),
            ("TTBR0_EL12", TTBR0_EL12),
            ("TTBR1_EL12", TTBR1_EL12),
            ("VBAR_EL12", VBAR_EL12),
            ("SP_EL1", SP_EL1),
            ("TPIDR_EL1", TPIDR_EL1),
        ]
        regs: dict[str, int] = {}
        for name, sr in sysreg_list:
            val = u.mrs(sr)
            regs[name] = val
            if not (args.crash_triage and args.json):
                print(f"{name:12s} = 0x{val:016x}")

        def _read_gva_bound(va: int, sz: int) -> bytes | None:
            return read_gva(iface, p, va, sz)

        # Capture the framebuffer BEFORE any optional CPU switch so a stalled secondary
        # or terminal PSCI_SYSTEM_RESET trap can never rob us of the live 30-bit screenshot!
        if not args.no_fb:
            fb_base, fb_w, fb_h, fb_stride = resolve_fb_geometry(
                fb_addr_arg=args.fb_addr,
                width_arg=args.width,
                height_arg=args.height,
                stride_arg=args.stride,
                ba=u.ba,
                profile=args.profile,
            )
            effective_hw30 = resolve_hw30(
                args.hw30,
                no_hw30_arg=args.no_hw30,
                ba=u.ba,
                profile=args.profile,
            )
            out_png = Path(args.fb_out)
            out_png.parent.mkdir(parents=True, exist_ok=True)
            nb = dump_fb(
                iface,
                out_png,
                fb_base=fb_base,
                hw30=effective_hw30,
                native=args.native,
                width=fb_w,
                height=fb_h,
                stride=fb_stride,
            )
            if not (args.crash_triage and args.json):
                print(
                    f"\n=== Framebuffer saved to {out_png} "
                    f"({fb_w}x{fb_h} stride={fb_stride} @ 0x{fb_base:x}, non_black={nb}, hw30={effective_hw30}, native={args.native}) ==="
                )

        # Never run hv_switch_cpu + p.exit(2) if the halted CPU is trapped in a terminal
        # PSCI SYSTEM_OFF/SYSTEM_RESET HVC/SMC (other CPUs are already frozen by ntoskrnl
        # and hv_rendezvous/p.exit(2) would hang or leave the terminal trap).
        esr_ec = (int(regs.get("ESR_EL2", 0)) >> 26) & 0x3F
        x0_val = int((initial_exc_info or {}).get("x", {}).get("X0", 0))
        terminal_psci_trap = esr_ec in (0x16, 0x17) and x0_val in (0x84000008, 0x84000009)

        all_cpus_data: list[dict[str, Any]] | None = None
        if args.all_cpus and not terminal_psci_trap:
            n_cpus = infer_cpu_count(
                profile=args.profile, ba=u.ba, cpu_count_arg=args.cpu_count
            )
            all_cpus_data = sweep_all_cpus(
                iface,
                p,
                u,
                cpu_count=n_cpus,
                events=exc_events,
                read_gva_fn=_read_gva_bound,
                sysreg_map=dict(sysreg_list),
                initial_regs=regs,
                initial_exc_info=initial_exc_info,
            )

        if args.crash_triage:
            x29_val = int(args.x29, 0) if args.x29 else None
            summary = run_crash_triage(
                regs,
                _read_gva_bound,
                x29=x29_val,
                exc_info=initial_exc_info,
                cpus=all_cpus_data,
            )
            if args.json:
                print(json.dumps(summary, indent=2))
            else:
                print()
                print(format_crash_triage(summary))
        else:
            if initial_exc_info:
                print(
                    f"\n=== Captured ExcInfo: cpu={initial_exc_info['cpu_id']} "
                    f"mpidr={initial_exc_info['mpidr_hex']} "
                    f"SP_EL0={initial_exc_info['sp_el0_hex']} SP_EL1={initial_exc_info['sp_el1_hex']} ==="
                )
            elr = regs["ELR_EL2"]
            code = read_gva(iface, p, elr - 32, 64)
            if code:
                print("\n=== Disassembly around ELR_EL2 ===")
                cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
                for ins in cs.disasm(code, elr - 32):
                    mark = " >>>" if ins.address == elr else "    "
                    print(f"{mark} 0x{ins.address:016x}: {ins.mnemonic:8s} {ins.op_str}")

            # Walk SP_EL1 stack for frame pointers, return addresses, and potential BugCheck codes
            sp = regs["SP_EL1"]
            stack = read_gva(iface, p, sp, 0x1000)
            if stack:
                print(f"\n=== Top of SP_EL1 (0x{sp:016x}, first 40 qwords) ===")
                qwords = struct.unpack_from("<512Q", stack, 0)
                for i in range(40):
                    v = qwords[i]
                    note = ""
                    if v in KNOWN_BUGCHECKS:
                        note = f"  <-- KNOWN BUGCHECK: {KNOWN_BUGCHECKS[v]}"
                    elif 0xFFFFF80000000000 <= v <= 0xFFFFF8FFFFFFFFFF:
                        note = "  <-- kernel code/data ptr"
                    print(f"  [SP+0x{i*8:03x}] = 0x{v:016x}{note}")

                print("\n=== Scanning 4 KiB stack for known BugCheck codes & ASCII/UTF-16 stop strings ===")
                for i, v in enumerate(qwords):
                    if v in KNOWN_BUGCHECKS:
                        print(f"  [SP+0x{i*8:03x}] = 0x{v:08x} ({KNOWN_BUGCHECKS[v]})")
                        for j in range(1, 5):
                            if i + j < len(qwords):
                                print(f"      +0x{(i+j)*8:03x}: 0x{qwords[i+j]:016x}")

            # Find ntoskrnl PE header by scanning backwards from ELR in 4 KiB steps (up to 16 MiB)
            pe_info = find_pe_image_for_va(_read_gva_bound, elr, max_pages=4096)
            if pe_info:
                mod = f" ({pe_info['pdb']})" if pe_info.get("pdb") else ""
                print(
                    f"\n=== Found PE image containing ELR @ {pe_info['base_hex']}{mod} "
                    f"(ELR RVA = +0x{pe_info['rva']:x}) ==="
                )

            if all_cpus_data:
                print(f"\n=== All-CPUs Sweep ({len(all_cpus_data)} checked) ===")
                for c in all_cpus_data:
                    if not c.get("active"):
                        continue
                    c_esr = c.get("esr_decoded") or {}
                    print(
                        f"  CPU#{c['cpu_id']:02d}: PC={c['pc_hex']} ESR={c_esr.get('hex')} "
                        f"SP_EL1={c['sp_el1_hex']} TPIDR={c['tpidr_el1_hex']} "
                        f"frames={len(c.get('backtrace') or [])}"
                    )

        if args.resume and not terminal_psci_trap:
            try:
                p.exit(2)  # EXC_RET_HANDLED -> resume guest seamlessly
                if not (args.crash_triage and args.json):
                    print("=== Guest resumed seamlessly (EXC_RET_HANDLED=2) ===")
            except Exception as exc:
                if not (args.crash_triage and args.json):
                    print(f"=== Resume note: {exc} ===")
        return 0
    finally:
        try:
            if getattr(iface, "dev", None) is not None:
                iface.dev.close()
        except Exception:
            pass


if __name__ == "__main__":
    sys.exit(main())

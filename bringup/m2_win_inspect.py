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

KNOWN_DISPLAY_PROFILES: dict[str, tuple[int, int, int, int]] = {
    "mac14_2": (0xBE18B0000, 2560, 1664, 10240),
    "t8112": (0xBE18B0000, 2560, 1664, 10240),
    "mac14_15": (0xBE2000000, 2880, 1864, 11520),
    "j415": (0xBE2000000, 2880, 1864, 11520),
    "mac16_13": (0x103FE000000, 2880, 1864, 11520),
    "j715": (0x103FE000000, 2880, 1864, 11520),
    "t8132": (0x103FE000000, 2880, 1864, 11520),
    "mac16_7": (0x105FE000000, 3024, 1964, 12096),
    "t6040": (0x105FE000000, 3024, 1964, 12096),
    "mac16_5": (0x10BD1474000, 3456, 2234, 13824),
    "t6041": (0x10BD1474000, 3456, 2234, 13824),
}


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
        stride = w * 4
    elif isinstance(live_stride, int) and live_stride >= w * 4:
        stride = live_stride
    else:
        stride = def_stride if w == def_w else w * 4

    return fb_base, w, h, stride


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
) -> dict[str, Any]:
    """Run strictly read-only ARM64 Windows kernel crash triage and return structured summary."""
    elr = int(regs.get("ELR_EL2", 0))
    sp = int(regs.get("SP_EL1", 0))
    tpidr = int(regs.get("TPIDR_EL1", 0))
    esr = int(regs.get("ESR_EL2", 0))
    far = int(regs.get("FAR_EL2", 0))
    spsr = int(regs.get("SPSR_EL2", 0))

    pe_cache: dict[int, dict[str, Any] | None] = {}
    elr_pe = find_pe_image_for_va(read_gva_fn, elr, max_pages=4096, cache=pe_cache)
    kpcr = inspect_kpcr(read_gva_fn, tpidr)

    stack_bytes = read_gva_fn(sp, 0x1000) if is_kernel_va(sp) else None
    stack_scan = scan_stack_bugchecks(stack_bytes, sp) if stack_bytes else {"bugchecks": [], "module_strings": []}
    frames = walk_arm64_frame_pointers(
        read_gva_fn, sp=sp, x29=x29, stack_bytes=stack_bytes, max_frames=32, pe_cache=pe_cache
    )

    all_bugchecks = list(stack_scan["bugchecks"])
    for hit in kpcr["kpcr_bugcheck_hits"]:
        if not any(b["code"] == hit["code"] for b in all_bugchecks):
            all_bugchecks.append(hit)

    primary_bc = all_bugchecks[0] if all_bugchecks else None
    return {
        "schema": "asiwin.crash_triage/1",
        "read_only": True,
        "registers": {k: f"0x{int(v):016x}" for k, v in regs.items()},
        "elr_el2": f"0x{elr:016x}",
        "spsr_el2": f"0x{spsr:016x}",
        "far_el2": f"0x{far:016x}",
        "sp_el1": f"0x{sp:016x}",
        "esr_decoded": decode_esr_el2(esr),
        "faulting_image": elr_pe,
        "kpcr": kpcr,
        "primary_bugcheck": primary_bc,
        "bugchecks": all_bugchecks,
        "module_strings": stack_scan["module_strings"],
        "backtrace": frames,
    }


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

    bc = summary.get("primary_bugcheck")
    if bc:
        params = ", ".join(bc.get("params", [])) or "n/a"
        lines.append(f"BugCheck  : {bc['code_hex']} ({bc['name']}) params=[{params}]")
    else:
        lines.append("BugCheck  : none detected in top 4 KiB stack / KPCR")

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

    return "\n".join(lines)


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
    ap.add_argument("--hw30", action="store_true", help="Decode 30-bit x2r10g10b10 hardware panel pixels")
    ap.add_argument("--native", action="store_true", help="Save full 1:1 native Retina PNG (crisp console text)")
    ap.add_argument("--fb-only", action="store_true", help="Capture framebuffer only (skip kernel stack/PE scan)")
    ap.add_argument("--no-fb", action="store_true")
    ap.add_argument(
        "--crash-triage",
        action="store_true",
        help="Inspect ELR_EL2, SP_EL1, TPIDR_EL1 (KPCR), walk ARM64 x29 frame pointers, detect BugChecks, and dump structured crash summary",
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
    from m1n1.proxy import M1N1Proxy, UartInterface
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
    iface.dev.timeout = 5.0
    time.sleep(0.05)
    while getattr(iface.dev, "in_waiting", 0) > 0:
        iface.dev.read(iface.dev.in_waiting)
        time.sleep(0.02)
    iface.nop()
    time.sleep(0.08)
    while getattr(iface.dev, "in_waiting", 0) > 0:
        iface.dev.read(iface.dev.in_waiting)
        time.sleep(0.02)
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
            out_png = Path(args.fb_out)
            out_png.parent.mkdir(parents=True, exist_ok=True)
            nb = dump_fb(
                iface,
                out_png,
                fb_base=fb_base,
                hw30=args.hw30,
                native=args.native,
                width=fb_w,
                height=fb_h,
                stride=fb_stride,
            )
            print(
                f"\n=== Framebuffer saved to {out_png} "
                f"({fb_w}x{fb_h} stride={fb_stride} @ 0x{fb_base:x}, non_black={nb}, hw30={args.hw30}, native={args.native}) ==="
            )
        if args.resume:
            try:
                p.exit(2)
                print("=== Guest resumed seamlessly (EXC_RET_HANDLED=2) ===")
            except Exception as exc:
                print(f"=== Resume note: {exc} ===")
        return 0
    u = ProxyUtils(p, heap_size=2 * 1024 * 1024)
    _assert_no_m1n1_setup()

    regs = {}
    for name, sr in [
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
    ]:
        val = u.mrs(sr)
        regs[name] = val
        if not (args.crash_triage and args.json):
            print(f"{name:12s} = 0x{val:016x}")

    if args.crash_triage:
        x29_val = int(args.x29, 0) if args.x29 else None
        summary = run_crash_triage(
            regs,
            lambda va, sz: read_gva(iface, p, va, sz),
            x29=x29_val,
        )
        if args.json:
            print(json.dumps(summary, indent=2))
        else:
            print()
            print(format_crash_triage(summary))
    else:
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
        pe_info = find_pe_image_for_va(lambda va, sz: read_gva(iface, p, va, sz), elr, max_pages=4096)
        if pe_info:
            mod = f" ({pe_info['pdb']})" if pe_info.get("pdb") else ""
            print(
                f"\n=== Found PE image containing ELR @ {pe_info['base_hex']}{mod} "
                f"(ELR RVA = +0x{pe_info['rva']:x}) ==="
            )

    if not args.no_fb:
        fb_base, fb_w, fb_h, fb_stride = resolve_fb_geometry(
            fb_addr_arg=args.fb_addr,
            width_arg=args.width,
            height_arg=args.height,
            stride_arg=args.stride,
            ba=u.ba,
        )
        out_png = Path(args.fb_out)
        out_png.parent.mkdir(parents=True, exist_ok=True)
        nb = dump_fb(
            iface,
            out_png,
            fb_base=fb_base,
            hw30=args.hw30,
            native=args.native,
            width=fb_w,
            height=fb_h,
            stride=fb_stride,
        )
        if not (args.crash_triage and args.json):
            print(
                f"\n=== Framebuffer saved to {out_png} "
                f"({fb_w}x{fb_h} stride={fb_stride} @ 0x{fb_base:x}, non_black={nb}, hw30={args.hw30}, native={args.native}) ==="
            )
    if args.resume:
        try:
            p.exit(2)  # EXC_RET_HANDLED -> resume guest seamlessly
            if not (args.crash_triage and args.json):
                print("=== Guest resumed seamlessly (EXC_RET_HANDLED=2) ===")
        except Exception as exc:
            if not (args.crash_triage and args.json):
                print(f"=== Resume note: {exc} ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

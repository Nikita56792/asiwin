#!/usr/bin/env python3
"""
Live RAM-only USB-C loader for Apple M4 family (M4 Max T6041 / M4 Pro T6040 / M4 T8132)
over m1n1 proxy.

STRICT SAFETY:
  - NEVER imports m1n1.setup or m1n1.hw.pmu (enforced by runtime sys.modules guard).
  - NEVER writes disk, NVRAM, or PMU registers.
  - Allows ONLY /dev/cu.usbmodem* m1n1 proxy TTYs.

Subcommands:
  chainload   : Chainload m1n1-m4/unified-m1n1-win m1n1.macho into M4 RAM
  boot-uefi   : Initialize hv_win (42-bit vGICv3 + PSCI + VMID1 + HVC console) and boot
                ASI_WIN_EFI-{t8132,t6040,t6041}-hvc.fd in M4 RAM
  adt-dump    : Dump live binary ADT + soc_profiles summary in 1 command (also --adt-dump)
  render-dts  : Offline render of guest DTS for t8132 / t6040 / t6040-12c / t6041 / t6041-14c
  exit-guest  : Return from active EL1 guest to top-level m1n1 proxy (EXC_EXIT_GUEST)
  cold-reboot : Cleanly reboot M4 target back to cold m1n1 proxy
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path
from typing import Any

M1N1_PROXY = Path("/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient")


def _assert_no_m1n1_setup() -> None:
    assert "m1n1.setup" not in sys.modules, "SAFETY: m1n1.setup banned"
    assert "m1n1.hw.pmu" not in sys.modules, "SAFETY: m1n1.hw.pmu banned"


_assert_no_m1n1_setup()


def _import_m1n1() -> dict[str, Any]:
    """Lazily import safe m1n1 proxyclient modules (NEVER m1n1.setup or m1n1.hw.pmu)."""
    if str(M1N1_PROXY) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXY))
    from construct import Array, Int64ul
    from m1n1.adt import load_adt
    from m1n1.bootmem import BOOT_BLOBS, copy_boot_blobs, find_boot_blobs
    from m1n1.macho import MachO
    from m1n1.proxy import EXC, START, M1N1Proxy, UartInterface
    from m1n1.proxyutils import ProxyUtils
    from m1n1.sysreg import (
        CNTP_CTL_EL02,
        CNTV_CTL_EL02,
        CNTVOFF_EL2,
        CPACR_EL12,
        MAIR_EL12,
        SCTLR_EL12,
        TCR_EL12,
        TTBR0_EL12,
        TTBR1_EL12,
        VBAR_EL12,
    )
    from m1n1.tgtypes import BootArgs_r1, BootArgs_r2, BootArgs_r3
    from m1n1.utils import align

    _assert_no_m1n1_setup()
    return {
        "Array": Array,
        "Int64ul": Int64ul,
        "load_adt": load_adt,
        "BOOT_BLOBS": BOOT_BLOBS,
        "copy_boot_blobs": copy_boot_blobs,
        "find_boot_blobs": find_boot_blobs,
        "MachO": MachO,
        "EXC": EXC,
        "START": START,
        "M1N1Proxy": M1N1Proxy,
        "UartInterface": UartInterface,
        "ProxyUtils": ProxyUtils,
        "CNTP_CTL_EL02": CNTP_CTL_EL02,
        "CNTV_CTL_EL02": CNTV_CTL_EL02,
        "CNTVOFF_EL2": CNTVOFF_EL2,
        "CPACR_EL12": CPACR_EL12,
        "MAIR_EL12": MAIR_EL12,
        "SCTLR_EL12": SCTLR_EL12,
        "TCR_EL12": TCR_EL12,
        "TTBR0_EL12": TTBR0_EL12,
        "TTBR1_EL12": TTBR1_EL12,
        "VBAR_EL12": VBAR_EL12,
        "BootArgs_r1": BootArgs_r1,
        "BootArgs_r2": BootArgs_r2,
        "BootArgs_r3": BootArgs_r3,
        "align": align,
    }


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


def sanitize_serial_number(raw: Any, max_len: int = 64) -> str | None:
    """Sanitize a raw ADT/CLI serial number into safe printable ASCII (or None if empty/invalid)."""
    if raw is None:
        return None
    if isinstance(raw, (list, tuple)):
        if not raw:
            return None
        raw = raw[0]
        if raw is None:
            return None
    if isinstance(raw, (bytes, bytearray, memoryview)):
        raw_bytes = bytes(raw).split(b"\x00", 1)[0]
        text = raw_bytes.decode("ascii", errors="ignore")
    elif isinstance(raw, str):
        text = raw.split("\x00", 1)[0]
    else:
        return None

    cleaned = "".join(ch for ch in text if 0x20 <= ord(ch) <= 0x7E).strip()
    if not cleaned:
        return None
    return cleaned[:max_len]


def escape_dts_string(value: str) -> str:
    """Escape a string literal for safe inclusion inside double-quoted DTS property syntax."""
    safe = value.replace("\x00", "").replace("\r", "").replace("\n", "")
    return safe.replace("\\", "\\\\").replace('"', '\\"')


def extract_adt_serial_number(adt: Any) -> str | None:
    """Safely extract and sanitize `/serial-number` from a live m1n1 ADT (never raises)."""
    if adt is None:
        return None

    candidates: list[Any] = []
    try:
        root = adt["/"]
        if root is not None:
            candidates.append(root)
    except Exception:
        pass
    candidates.append(adt)

    for node in candidates:
        try:
            props = getattr(node, "_properties", None)
            if isinstance(props, dict):
                for key in ("serial-number", "serial_number"):
                    if key in props:
                        cleaned = sanitize_serial_number(props[key])
                        if cleaned:
                            return cleaned
        except Exception:
            pass

        for key in ("serial-number", "serial_number", "/serial-number"):
            try:
                val = node.get(key) if (hasattr(node, "get") and callable(node.get)) else node[key]
                cleaned = sanitize_serial_number(val)
                if cleaned:
                    return cleaned
            except Exception:
                pass

        for attr in ("serial_number", "serial-number"):
            try:
                val = getattr(node, attr, None)
                cleaned = sanitize_serial_number(val)
                if cleaned:
                    return cleaned
            except Exception:
                pass

    return None


def assert_safe_output_path(path: str | Path, role: str = "output") -> Path:
    """Refuse /dev/* paths (raw or symlink-resolved) and block/char devices."""
    raw = str(path)
    p = Path(path).expanduser()
    norm_raw = os.path.normpath(raw)
    if norm_raw == "/dev" or norm_raw.startswith("/dev/"):
        raise ValueError(f"REFUSED device path for {role}: {raw}")
    try:
        resolved = p.resolve(strict=False)
    except OSError:
        resolved = p
    norm_res = os.path.normpath(str(resolved))
    if norm_res == "/dev" or norm_res.startswith("/dev/"):
        raise ValueError(f"REFUSED symlink/resolved device path for {role}: {raw} -> {norm_res}")
    if p.exists():
        st = p.stat()
        if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode):
            raise ValueError(f"REFUSED block/char device for {role}: {raw}")
    return p


def _adt_node_get(node: Any, key: str, default: Any = None) -> Any:
    """Safely read a property or child from either an m1n1 AdtNode or a plain dict."""
    if node is None:
        return default
    try:
        props = getattr(node, "_properties", None)
        if isinstance(props, dict) and key in props:
            return props[key]
    except Exception:
        pass
    try:
        if hasattr(node, "get") and callable(node.get):
            val = node.get(key)
            if val is not None:
                return val
    except Exception:
        pass
    try:
        return node[key]
    except Exception:
        pass
    try:
        attr_key = key.replace("-", "_")
        if hasattr(node, attr_key):
            return getattr(node, attr_key)
    except Exception:
        pass
    return default


def _count_adt_cpus(adt: Any) -> int:
    try:
        cpus = adt["/cpus"]
    except Exception:
        try:
            cpus = adt["cpus"]
        except Exception:
            return 0
    if isinstance(cpus, dict):
        return sum(1 for k in cpus if str(k).startswith("cpu"))
    try:
        return sum(1 for c in cpus if getattr(c, "name", "").startswith("cpu"))
    except Exception:
        return 0


def detect_m4_soc_from_adt(adt: Any) -> str:
    """Detect M4 target profile ('t6041', 't6041-14c', 't6040', 't6040-12c', or 't8132') from live ADT."""
    if adt is None:
        return "t6041"
    chip_id = 0
    for chosen_path in ("/chosen", "chosen"):
        try:
            chosen = adt[chosen_path]
        except Exception:
            continue
        raw_chip = _adt_node_get(chosen, "chip_id")
        if raw_chip is None:
            raw_chip = _adt_node_get(chosen, "chip-id")
        if raw_chip is not None:
            try:
                chip_id = int(raw_chip)
                break
            except Exception:
                pass

    if chip_id == 0x8132:
        return "t8132"
    if chip_id == 0x6040:
        cpu_cnt = _count_adt_cpus(adt)
        if cpu_cnt == 12:
            return "t6040-12c"
        return "t6040"
    if chip_id == 0x6041:
        cpu_cnt = _count_adt_cpus(adt)
        if cpu_cnt == 14:
            return "t6041-14c"
        return "t6041"
    # Root model / target-type fallback (e.g. Mac16,13 / J715AP)
    for root_path in ("/", ""):
        try:
            root = adt[root_path]
        except Exception:
            continue
        for k in ("model", "target-type", "target_type"):
            v = _adt_node_get(root, k)
            if isinstance(v, (bytes, bytearray)):
                v = v.decode("ascii", errors="ignore").rstrip("\x00")
            if isinstance(v, str):
                u = v.upper()
                if any(tok in u for tok in ("MAC16,13", "MAC16,12", "MAC16,10", "MAC16,1", "MAC16,2", "MAC16,3", "J715", "J713", "J604")):
                    return "t8132"
                if any(tok in u for tok in ("MAC16,7", "MAC16,8", "MAC16,11", "J616S", "J614S")):
                    return "t6040"
    return "t6041"


P_HEAPBLOCK_SET_LIMIT = 0x604
P_HV_WIN_INIT = 0xC14
P_HV_WIN_FB_SHADOW = 0xC15
P_HV_WIN_MTP_FW = 0xC16

HV_WIN_FLAG_PCIE = 1 << 0       # 0x0001
HV_WIN_FLAG_XHCI = 1 << 1       # 0x0002
HV_WIN_FLAG_ANS = 1 << 2        # 0x0004
HV_WIN_FLAG_MTP = 1 << 3        # 0x0008
HV_WIN_FLAG_AGX = 1 << 4        # 0x0010
HV_WIN_FLAG_VTPM = 1 << 5       # 0x0020 (vTPM 2.0 CRB)
HV_WIN_FLAG_POWER = 1 << 7      # 0x0080 (PEP0 / SMC0 / UCM0)
HV_WIN_FLAG_AUDIO = 1 << 8      # 0x0100 (AUD0)
HV_WIN_FLAG_CAMERA = 1 << 9     # 0x0200 (CAM0, T6041 AIC3 646 -> SPI 715)
HV_WIN_FLAG_EXT_DP = 1 << 10    # 0x0400 (ATC1, Port 0 strictly protected)
HV_WIN_FLAG_MEDIA = 1 << 22          # 0x400000 (MED0)
HV_WIN_FLAG_ANE = 1 << 23            # 0x800000 (ANE0)
HV_WIN_FLAG_VGIC_DIRECT_ICC = 1 << 25  # 0x02000000 (opt-in direct vGIC ICC_*)

MIB = 1024 * 1024
GIB = 1024 * MIB
M4_PHYS_BASE_DEFAULT = 0x10000000000  # 1 TiB (42-bit Apple M4 DRAM base)
GUEST_RAM_ALIGN = 32 * MIB

# 42-bit vGICv3 window (matches m1n1 hv_win_vgic.h & acpi/src/profiles.c)
VGIC_DIST_BASE_42 = 0x5000000000
VGIC_DIST_SIZE = 0x00010000
VGIC_REDIST_BASE_42 = 0x5100000000
VGIC_REDIST_STRIDE = 0x00020000

M4_SOC_SPECS: dict[str, dict[str, Any]] = {
    "t6041": {
        "chip_id": 0x6041,
        "model": "Apple MacBook Pro (M4 Max, Mac16,5, AsiWin EL2)",
        "compatible": '"apple,j616", "apple,t6041", "linux,dummy-virt"',
        "bootargs": "asiwin.soc=t6041",
        "efi_default": Path("/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6041-hvc.fd"),
        # 4E + 6P + 6P (16 cores)
        "mpidrs": [
            0x00000, 0x00001, 0x00002, 0x00003,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104, 0x10105,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204, 0x10205,
        ],
        # Split-BAR ANS2 (Mac16,5 live IODT): reg[0]=NVMe, reg[1]=ASC, reg[2]=NVMMU
        "ans_compat": '"apple,t6041-ans2", "apple,nvme-ans2"',
        "ans_regs": [
            (0x44DCC0000, 0x10000),
            (0x409600000, 0x88000),
            (0x40DCC0000, 0x60010),
        ],
    },
    "t6041-14c": {
        "chip_id": 0x6041,
        "model": "Apple MacBook Pro (M4 Max 14-core, Mac16,5, AsiWin EL2)",
        "compatible": '"apple,j616", "apple,t6041", "linux,dummy-virt"',
        "bootargs": "asiwin.soc=t6041",
        "efi_default": Path("/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6041-hvc.fd"),
        # 4E + 5P + 5P (14 cores)
        "mpidrs": [
            0x00000, 0x00001, 0x00002, 0x00003,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204,
        ],
        "ans_compat": '"apple,t6041-ans2", "apple,nvme-ans2"',
        "ans_regs": [
            (0x44DCC0000, 0x10000),
            (0x409600000, 0x88000),
            (0x40DCC0000, 0x60010),
        ],
    },
    "t6040": {
        "chip_id": 0x6040,
        "model": "Apple MacBook Pro (M4 Pro, Mac16,7, AsiWin EL2)",
        "compatible": '"apple,j616s", "apple,t6040", "linux,dummy-virt"',
        "bootargs": "asiwin.soc=t6040",
        "efi_default": Path("/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6040-hvc.fd"),
        # 4E + 5P + 5P (14 cores)
        "mpidrs": [
            0x00000, 0x00001, 0x00002, 0x00003,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204,
        ],
        # Split-BAR ANS2 T604x layout (overridden from live ADT when available)
        "ans_compat": '"apple,t6040-ans2", "apple,t6041-ans2", "apple,nvme-ans2"',
        "ans_regs": [
            (0x44DCC0000, 0x10000),
            (0x409600000, 0x88000),
            (0x40DCC0000, 0x60010),
        ],
    },
    "t6040-12c": {
        "chip_id": 0x6040,
        "model": "Apple MacBook Pro (M4 Pro 12-core, Mac16,8, AsiWin EL2)",
        "compatible": '"apple,j614s", "apple,t6040", "linux,dummy-virt"',
        "bootargs": "asiwin.soc=t6040",
        "efi_default": Path("/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t6040-hvc.fd"),
        # 4E + 4P + 4P (12 cores)
        "mpidrs": [
            0x00000, 0x00001, 0x00002, 0x00003,
            0x10100, 0x10101, 0x10102, 0x10103,
            0x10200, 0x10201, 0x10202, 0x10203,
        ],
        "ans_compat": '"apple,t6040-ans2", "apple,t6041-ans2", "apple,nvme-ans2"',
        "ans_regs": [
            (0x44DCC0000, 0x10000),
            (0x409600000, 0x88000),
            (0x40DCC0000, 0x60010),
        ],
    },
    "t8132": {
        "chip_id": 0x8132,
        "machine_model": "Mac16,13",
        "target_type": "J715AP",
        "default_dram_gb": 16,
        "display": {"width": 2880, "height": 1864, "stride": 11520},
        "model": "Apple MacBook Air 15-inch (Mac16,13, M4, T8132 / J715AP, AsiWin EL2)",
        "compatible": '"apple,j715", "apple,t8132", "apple,j604", "linux,dummy-virt"',
        "bootargs": "asiwin.soc=t8132",
        "efi_default": Path("/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8132-hvc.fd"),
        # 6E + 4P (10 cores)
        "mpidrs": [
            0x00000, 0x00001, 0x00002, 0x00003, 0x00004, 0x00005,
            0x10100, 0x10101, 0x10102, 0x10103,
        ],
        # Split-BAR ANS2 T8132 live-verified on Mac16,13 (J715AP)
        "ans_compat": '"apple,t8132-ans2", "apple,t6041-ans2", "apple,nvme-ans2"',
        "ans_regs": [
            (0x4C5CC0000, 0x10000),
            (0x481600000, 0x88000),
            (0x485CC0000, 0x60000),
        ],
        # Live Mac16,13 (J715AP) verified CPU-physical MMIO windows
        "mmio": {
            "aic": (0x381000000, 0x1CC000),
            "uart0": (0x3AD200000, 0x4000),
            "pmgr": (0x380700000, 0xCC000),
            "sgx": (0x300000000, 0x4000000),
            "sgx_aux": (0x300D00000, 0x180000),
            "disp0": (0x308000000, 0xC20000),
            "dcp": (0x30AE00000, 0x88000),
            "usb_drd0": (0x402280000, 0x11800),
            "usb_drd1": (0x40A280000, 0x11800),
            "apcie": (0x1CB0000000, 0x10000000),
            "dart_apcie0": (0x490000000, 0x20000),
        },
    },
}

DEFAULT_MACHO = (
    Path("/Volumes/w11-dev/m1n1/m1n1-m4/build/m1n1.macho")
    if Path("/Volumes/w11-dev/m1n1/m1n1-m4/build/m1n1.macho").is_file()
    else Path("/Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.macho")
)
DTC = Path("/opt/homebrew/bin/dtc")


def align_up(value: int, alignment: int) -> int:
    return (int(value) + alignment - 1) & ~(alignment - 1)


def align_down(value: int, alignment: int) -> int:
    return int(value) & ~(alignment - 1)


def compute_dynamic_ram_layout(
    *,
    phys_base: int,
    mem_size: int,
    heap_top: int,
    fb_width: int,
    fb_height: int,
    fb_stride: int,
    hw_fb_base: int,
    fb_depth: int,
    ram_gb: str | int | float,
    direct_fb: bool = False,
    winram_size: int | None = None,
    mtp_fw_size: int = 0,
    top_of_kernel_data: int = 0,
) -> dict[str, Any]:
    """Compute dynamic 42-bit M4 guest RAM, shadow FB, RAM-disk, and MTP firmware layout."""
    ram_end = int(phys_base) + int(mem_size)
    fb_size = align_up(int(fb_stride) * int(fb_height), 0x10000)
    use_shadow_fb = ((int(fb_depth) & 0xFF) == 30) and not direct_fb

    fw_need = align_up(max(int(mtp_fw_size), 1 * MIB), 1 * MIB)
    top_reserve = max(32 * MIB, fb_size + max(8 * MIB, fw_need))
    shadow_fb_base = align_down(ram_end - top_reserve, GUEST_RAM_ALIGN)
    fw_addr = align_up(shadow_fb_base + fb_size, 1 * MIB)
    while fw_addr + fw_need > ram_end:
        shadow_fb_base -= GUEST_RAM_ALIGN
        fw_addr = align_up(shadow_fb_base + fb_size, 1 * MIB)

    fb_base = shadow_fb_base if use_shadow_fb else int(hw_fb_base)
    ceiling_pa = shadow_fb_base

    default_guest_base = int(phys_base) + 0x10000000  # +256 MiB above DRAM start (0x10010000000)
    el2_ceiling = max(int(heap_top), int(top_of_kernel_data))
    min_guest_ram_base = align_up(el2_ceiling + 32 * MIB, GUEST_RAM_ALIGN)
    ctxr_floor = align_up(int(top_of_kernel_data), 16 * MIB) if top_of_kernel_data else 0
    guest_ram_base = max(default_guest_base, min_guest_ram_base, ctxr_floor)
    if guest_ram_base >= ceiling_pa:
        raise ValueError(
            f"guest_ram_base 0x{guest_ram_base:x} exceeds dynamic DRAM ceiling 0x{ceiling_pa:x}"
        )

    ramdisk_total: int | None = None
    if winram_size is not None:
        ramdisk_total = align_up(int(winram_size) + 4096, 1 * MIB)

    avail_for_guest = ceiling_pa - guest_ram_base - (ramdisk_total or 0)
    max_guest_ram_size = align_down(avail_for_guest, GUEST_RAM_ALIGN)
    if max_guest_ram_size <= 0:
        raise ValueError(
            f"Insufficient DRAM between 0x{guest_ram_base:x} and ceiling 0x{ceiling_pa:x}"
        )

    ram_spec = str(ram_gb).strip().lower()
    if ram_spec == "max":
        guest_ram_size = max_guest_ram_size
    else:
        gb_val = float(ram_spec)
        if gb_val <= 0:
            raise ValueError(f"--ram-gb must be positive, got {ram_gb!r}")
        guest_ram_size = align_down(int(round(gb_val * GIB)), GUEST_RAM_ALIGN)
        if guest_ram_size <= 0:
            raise ValueError(f"--ram-gb {ram_gb!r} is smaller than 32 MiB alignment")
        if guest_ram_size > max_guest_ram_size:
            raise ValueError(
                f"--ram-gb {ram_gb} ({guest_ram_size // MIB} MiB) exceeds safe ceiling "
                f"0x{ceiling_pa:x} (max {max_guest_ram_size / GIB:.2f} GiB)"
            )

    ramdisk_base = (guest_ram_base + guest_ram_size) if ramdisk_total is not None else None
    return {
        "ram_end": ram_end,
        "min_guest_ram_base": min_guest_ram_base,
        "guest_ram_base": guest_ram_base,
        "guest_ram_size": guest_ram_size,
        "max_guest_ram_size": max_guest_ram_size,
        "ceiling_pa": ceiling_pa,
        "use_shadow_fb": use_shadow_fb,
        "shadow_fb_base": shadow_fb_base,
        "fb_base": fb_base,
        "hw_fb_base": int(hw_fb_base),
        "fb_width": int(fb_width),
        "fb_height": int(fb_height),
        "fb_stride": int(fb_stride),
        "fb_size": fb_size,
        "fw_addr": fw_addr,
        "ramdisk_base": ramdisk_base,
        "ramdisk_total": ramdisk_total,
    }


def _fmt_reg_cell(base: int, size: int) -> str:
    return (
        f"<0x{(base >> 32):x} 0x{(base & 0xFFFFFFFF):x} "
        f"0x{(size >> 32):x} 0x{(size & 0xFFFFFFFF):x}>"
    )


def render_guest_dts(
    soc: str,
    guest_ram_base: int,
    guest_ram_size: int,
    fb_base: int,
    fb_w: int,
    fb_h: int,
    fb_stride: int,
    ramdisk_base: int | None = None,
    ramdisk_size: int | None = None,
    enable_ans_uefi: bool = False,
    enable_tpm: bool = False,
    serial_number: str | None = None,
    mpidrs_override: list[int] | None = None,
) -> str:
    """Render clean 42-bit FDT source (DTS) for AsiWinPkg M4 (T6041 / T8132)."""
    if soc not in M4_SOC_SPECS:
        raise ValueError(f"Unsupported M4 SoC {soc!r}; expected one of {sorted(M4_SOC_SPECS)}")
    spec = M4_SOC_SPECS[soc]
    mpidrs = mpidrs_override if mpidrs_override else spec["mpidrs"]

    cpu_nodes = []
    for mpidr in mpidrs:
        cpu_nodes.append(
            f"""        cpu@{mpidr:x} {{
            device_type = "cpu";
            compatible = "arm,armv8";
            reg = <0x0 0x{mpidr:x}>;
            enable-method = "psci";
        }};"""
        )

    resmem = ""
    if ramdisk_base is not None and ramdisk_size is not None:
        resmem = f"""
    reserved-memory {{
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        ramdisk@{ramdisk_base:x} {{
            compatible = "asi,ramdisk", "watari,ramdisk";
            reg = {_fmt_reg_cell(ramdisk_base, ramdisk_size)};
            no-map;
        }};
    }};"""

    ans_node = ""
    if enable_ans_uefi:
        ans_regs = spec["ans_regs"]
        reg_lines = ",\n              ".join(_fmt_reg_cell(b, s) for b, s in ans_regs)
        ans_node = f"""
    ans@{ans_regs[0][0]:x} {{
        compatible = {spec["ans_compat"]};
        reg = {reg_lines};
    }};"""

    tpm_node = ""
    if enable_tpm:
        tpm_node = """
    tpm@f4000000 {
        compatible = "asi,vtpm-crb", "tcg,tpm-crb", "microsoft,tpm-crb", "tcg,tpm-tis-mmio";
        reg = <0x0 0xf4000000 0x0 0x00005000>;
    };"""

    clean_serial = sanitize_serial_number(serial_number)
    serial_prop = (
        f'\n    serial-number = "{escape_dts_string(clean_serial)}";'
        if clean_serial
        else ""
    )

    gicr_size = max(len(mpidrs), 1) * VGIC_REDIST_STRIDE

    return f"""/dts-v1/;

/ {{
    model = "{spec["model"]}";
    compatible = {spec["compatible"]};{serial_prop}
    #address-cells = <2>;
    #size-cells = <2>;
    interrupt-parent = <&gic>;

    chosen {{
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        bootargs = "{spec["bootargs"]}";
        framebuffer@{fb_base:x} {{
            compatible = "simple-framebuffer";
            reg = {_fmt_reg_cell(fb_base, fb_stride * fb_h)};
            width = <{fb_w}>;
            height = <{fb_h}>;
            stride = <{fb_stride}>;
            format = "x8r8g8b8";
        }};
    }};

    memory@{guest_ram_base:x} {{
        device_type = "memory";
        reg = {_fmt_reg_cell(guest_ram_base, guest_ram_size)};
    }};
{resmem}
    cpus {{
        #address-cells = <2>;
        #size-cells = <0>;
{chr(10).join(cpu_nodes)}
    }};

    psci {{
        compatible = "arm,psci-1.0", "arm,psci-0.2";
        method = "hvc";
    }};

    gic: intc@{VGIC_DIST_BASE_42:x} {{
        compatible = "arm,gic-v3";
        #interrupt-cells = <3>;
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        interrupt-controller;
        reg = {_fmt_reg_cell(VGIC_DIST_BASE_42, VGIC_DIST_SIZE)},
              {_fmt_reg_cell(VGIC_REDIST_BASE_42, gicr_size)};
    }};

    timer {{
        compatible = "arm,armv8-timer";
        interrupts = <1 13 0x4>,
                     <1 14 0x4>,
                     <1 11 0x4>,
                     <1 10 0x4>;
        always-on;
    }};{ans_node}{tpm_node}
}};
"""


def build_guest_dtb(**kwargs: Any) -> bytes:
    dts = render_guest_dts(**kwargs)
    with tempfile.TemporaryDirectory() as td:
        dts_f = Path(td) / "guest.dts"
        dtb_f = Path(td) / "guest.dtb"
        dts_f.write_text(dts, encoding="utf-8")
        subprocess.run([str(DTC), "-I", "dts", "-O", "dtb", "-o", str(dtb_f), str(dts_f)], check=True)
        return dtb_f.read_bytes()


def build_wramdsk1_trailer(img_bytes: bytes) -> bytes:
    crc = zlib.crc32(img_bytes) & 0xFFFFFFFF
    trailer = bytearray(4096)
    trailer[0:8] = b"WRAMDSK1"
    struct.pack_into("<QI", trailer, 8, len(img_bytes), crc)
    return bytes(trailer)


def _drain_serial(iface: Any, settle_s: float = 0.05) -> None:
    dev = getattr(iface, "dev", None)
    if dev is None:
        return
    try:
        if hasattr(dev, "reset_input_buffer"):
            dev.reset_input_buffer()
        time.sleep(settle_s)
        while getattr(dev, "in_waiting", 0) > 0:
            dev.read(dev.in_waiting)
            time.sleep(0.02)
    except Exception:
        pass


def open_proxy(dev: str, heap_size: int = 64 * MIB, m1n1_heap: int = 128 * MIB):
    safe_dev = assert_safe_tty(dev)
    m = _import_m1n1()
    iface = m["UartInterface"](device=safe_dev, debug=False)
    _drain_serial(iface)
    for _ in range(4):
        try:
            iface.nop()
            time.sleep(0.03)
            if getattr(iface.dev, "in_waiting", 0) > 0:
                _drain_serial(iface)
                iface.nop()
            break
        except Exception:
            _drain_serial(iface, settle_s=0.1)
    else:
        _drain_serial(iface)
        iface.nop()
    p = m["M1N1Proxy"](iface, debug=False)
    u = m["ProxyUtils"](p, heap_size=heap_size, m1n1_heap=m1n1_heap)
    return iface, p, u


def assemble_relocator(entry: int, base_addr: int) -> bytes:
    src = f"""
.global _start
_start:
1:
    ldp x4, x5, [x1], #16
    stp x4, x5, [x2]
    dc cvau, x2
    ic ivau, x2
    add x2, x2, #16
    sub x3, x3, #16
    cbnz x3, 1b
    ldr x1, ={entry:#x}
    br x1
"""
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        s_f = td_p / "stub.S"
        o_f = td_p / "stub.o"
        elf_f = td_p / "stub.elf"
        bin_f = td_p / "stub.bin"
        s_f.write_text(src)
        subprocess.run(["/opt/homebrew/bin/aarch64-elf-as", "-o", str(o_f), str(s_f)], check=True)
        subprocess.run(
            ["/opt/homebrew/bin/aarch64-elf-ld", "-Ttext", f"{base_addr:#x}", "-o", str(elf_f), str(o_f)],
            check=True,
        )
        subprocess.run(["/opt/homebrew/bin/aarch64-elf-objcopy", "-O", "binary", str(elf_f), str(bin_f)], check=True)
        return bin_f.read_bytes()


def cmd_chainload(args: argparse.Namespace) -> int:
    m = _import_m1n1()
    macho_path = Path(args.macho)
    print(f"[M4-L2a] Opening m1n1 proxy on {args.dev}...")
    iface, p, u = open_proxy(args.dev)

    new_base = u.base
    macho = m["MachO"](macho_path.read_bytes())
    image, _ = macho.prepare_image()
    image += b"\x00\x00\x00\x00"
    entry = macho.entry - macho.vmin + new_base

    ba = u.ba
    adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
    adt_data = iface.readmem(adt_phys, ba.devtree_size)
    u.adt = m["load_adt"](adt_data)

    blobs, image_size = m["find_boot_blobs"](
        u.adt["chosen"]["memory-map"]._properties, m["BOOT_BLOBS"], m["align"](len(image))
    )
    bootargs_off = image_size
    bootargs_size = 0x4000
    image_size += bootargs_size

    image_addr = u.malloc(image_size + 0x1000)
    stub_addr = image_addr + image_size
    stub_bytes = assemble_relocator(entry, stub_addr)

    print(f"[M4-L2a] Chainloading {macho_path.name} ({len(image)} B, region 0x{image_size:x})...")
    m["copy_boot_blobs"](p, [(name, src, size, image_addr + off) for name, src, size, off in blobs])
    u.compressed_writemem(image_addr, image, True)
    p.dc_cvau(image_addr, len(image))

    for name, src, size, off in blobs:
        mm = u.adt["chosen"]["memory-map"]
        mm._properties[name] = (new_base + off, size)
        mm._types[name] = (m["Array"](2, m["Int64ul"]), False)
    u.adt["chosen"]["memory-map"].BootArgs = (new_base + bootargs_off, bootargs_size)

    new_adt = u.adt.build()
    assert len(new_adt) <= ba.devtree_size, f"ADT grew too large: {len(new_adt)} > {ba.devtree_size}"
    iface.writemem(adt_phys, new_adt)
    p.dc_cvau(adt_phys, len(new_adt))

    tba = ba.copy()
    tba.top_of_kernel_data = max(int(ba.top_of_kernel_data), new_base + image_size)
    if tba.revision <= 1:
        ba_bytes = m["BootArgs_r1"].build(tba)
    elif tba.revision == 2:
        ba_bytes = m["BootArgs_r2"].build(tba)
    else:
        ba_bytes = m["BootArgs_r3"].build(tba)
    iface.writemem(image_addr + bootargs_off, ba_bytes)

    iface.writemem(stub_addr, stub_bytes)
    p.dc_cvau(stub_addr, len(stub_bytes))
    p.ic_ivau(stub_addr, len(stub_bytes))

    print(f"[M4-L2a] Reloading unified-m1n1-win (entry=0x{entry:x})...")
    p.reload(stub_addr, new_base + bootargs_off, image_addr, new_base, image_size)
    iface.nop()
    print("[M4-L2a] SUCCESS: unified-m1n1-win is LIVE on M4 USB-C proxy!")
    return 0


def summarize_adt_for_soc_profiles(
    adt: Any,
    *,
    phys_base: int | None = None,
    mem_size: int | None = None,
) -> dict[str, Any]:
    """Build a privacy-safe `soc_profiles.json`-style summary from a live or dumped ADT."""
    soc_key = detect_m4_soc_from_adt(adt)
    spec = M4_SOC_SPECS[soc_key]

    def _decode_str(val: Any) -> str:
        if isinstance(val, (bytes, bytearray, memoryview)):
            return bytes(val).split(b"\x00", 1)[0].decode("ascii", errors="ignore").strip()
        if isinstance(val, (list, tuple)) and val:
            return _decode_str(val[0])
        if val is None:
            return ""
        return str(val).split("\x00", 1)[0].strip()

    root = None
    for rp in ("/", ""):
        try:
            root = adt[rp]
            break
        except Exception:
            pass
    if root is None and isinstance(adt, dict):
        root = adt.get("/", adt)

    chosen = None
    for cp in ("/chosen", "chosen"):
        try:
            chosen = adt[cp]
            break
        except Exception:
            pass

    target_type = _decode_str(_adt_node_get(root, "target-type"))
    model_str = _decode_str(_adt_node_get(root, "model"))
    chip_raw = _adt_node_get(chosen, "chip_id")
    if chip_raw is None:
        chip_raw = _adt_node_get(chosen, "chip-id")
    chip_id = int(chip_raw) if chip_raw is not None else int(spec["chip_id"])

    live_cpus = _count_adt_cpus(adt)
    dram_base = int(phys_base) if phys_base is not None else M4_PHYS_BASE_DEFAULT

    # Inspect key /arm-io nodes if present without failing if a node is absent.
    arm_io_nodes: dict[str, Any] = {}
    for node_name in ("aic", "uart0", "pmgr", "pmgr1", "apcie0", "ans2", "sgx", "gfx-asc", "disp0", "dcp"):
        for path in (f"/arm-io/{node_name}", f"arm-io/{node_name}"):
            try:
                node = adt[path]
                compat = _decode_str(_adt_node_get(node, "compatible"))
                entry: dict[str, Any] = {"present": True}
                if compat:
                    entry["compatible"] = compat
                reg = _adt_node_get(node, "reg")
                if reg is not None:
                    try:
                        if isinstance(reg, (list, tuple)):
                            entry["reg_count"] = len(reg)
                            if reg and isinstance(reg[0], (list, tuple)) and len(reg[0]) >= 2:
                                entry["reg0_base"] = hex(int(reg[0][0]))
                                entry["reg0_size"] = hex(int(reg[0][1]))
                        elif isinstance(reg, (bytes, bytearray)) and len(reg) >= 16:
                            b0, s0 = struct.unpack_from("<QQ", bytes(reg), 0)
                            entry["reg0_base"] = hex(b0)
                            entry["reg0_size"] = hex(s0)
                    except Exception:
                        pass
                arm_io_nodes[node_name] = entry
                break
            except Exception:
                continue

    return {
        "schema": "asiwin.m4-adt-summary/1",
        "detected_profile": soc_key,
        "soc": soc_key.split("-", 1)[0].upper(),
        "chip_id": hex(chip_id),
        "model": model_str or spec["model"],
        "target_type": target_type or "unknown",
        "pa_bits": 42,
        "dram_base": hex(dram_base),
        "dram_size_bytes": int(mem_size) if mem_size is not None else None,
        "cpus_detected": live_cpus or len(spec["mpidrs"]),
        "mpidrs_default": [hex(m) for m in spec["mpidrs"]],
        "vgic": {
            "window_type": "42-bit",
            "gicd_base": hex(VGIC_DIST_BASE_42),
            "gicr_base": hex(VGIC_REDIST_BASE_42),
            "gicr_stride": hex(VGIC_REDIST_STRIDE),
        },
        "arm_io_nodes": arm_io_nodes,
    }


def dump_live_adt(
    iface: Any,
    ba: Any,
    out_path: str | Path,
    *,
    load_adt_fn: Any = None,
) -> tuple[Any, dict[str, Any]]:
    """Dump live binary ADT to `out_path` and write + print a soc_profiles JSON summary."""
    _assert_no_m1n1_setup()
    safe_out = assert_safe_output_path(out_path, "adt-dump")
    safe_out.parent.mkdir(parents=True, exist_ok=True)

    adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
    adt_bytes = iface.readmem(adt_phys, ba.devtree_size)
    safe_out.write_bytes(adt_bytes)

    if load_adt_fn is None:
        load_adt_fn = _import_m1n1()["load_adt"]
    live_adt = load_adt_fn(adt_bytes)
    summary = summarize_adt_for_soc_profiles(
        live_adt,
        phys_base=getattr(ba, "phys_base", None),
        mem_size=getattr(ba, "mem_size", None),
    )
    summary["adt_bin_path"] = str(safe_out)
    summary["adt_size_bytes"] = len(adt_bytes)

    summary_path = Path(str(safe_out) + ".soc_profile.json")
    assert_safe_output_path(summary_path, "adt-dump summary")
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    print(f"[M4-ADT] Saved binary ADT ({len(adt_bytes)} B) -> {safe_out}")
    print(f"[M4-ADT] Saved soc_profiles summary -> {summary_path}")
    print(json.dumps(summary, indent=2))
    return live_adt, summary


def resolve_hv_win_flags(args: argparse.Namespace) -> int:
    hv_flags = int(getattr(args, "flags", 0))
    if getattr(args, "enable_tpm", False):
        hv_flags |= HV_WIN_FLAG_VTPM
    if getattr(args, "media", False):
        hv_flags |= HV_WIN_FLAG_MEDIA
    if getattr(args, "ane", False):
        hv_flags |= HV_WIN_FLAG_ANE
    if getattr(args, "enable_vgic_direct_icc", False):
        hv_flags |= HV_WIN_FLAG_VGIC_DIRECT_ICC
    return hv_flags


def cmd_boot_uefi(args: argparse.Namespace) -> int:
    m = _import_m1n1()
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = Path("/Volumes/w11-dev/runs") / f"m4-live-{args.label}-{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)
    log_path = run_dir / "uart.log"

    print(f"[M4-L2b] Connecting to unified-m1n1-win on {args.dev}...")
    iface, p, u = open_proxy(args.dev, heap_size=32 * MIB, m1n1_heap=64 * MIB)
    ba = u.ba
    hw_fb_base = ba.video.base
    fb_w, fb_h, fb_stride = ba.video.width, ba.video.height, ba.video.stride

    live_adt = None
    serial_number: str | None = sanitize_serial_number(args.serial) if args.serial else None
    dump_target = getattr(args, "boot_adt_dump", None) or getattr(args, "adt_dump", None)
    try:
        if dump_target:
            live_adt, _ = dump_live_adt(iface, ba, dump_target, load_adt_fn=m["load_adt"])
        else:
            adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
            live_adt = m["load_adt"](iface.readmem(adt_phys, ba.devtree_size))
        if not serial_number:
            serial_number = extract_adt_serial_number(live_adt)
    except Exception as exc:
        if dump_target:
            raise
        print(f"[M4-L2b] NOTE: ADT read note ({exc}); continuing with profile defaults")

    soc = detect_m4_soc_from_adt(live_adt) if args.soc == "auto" else args.soc
    efi_path = Path(args.efi) if args.efi else M4_SOC_SPECS[soc]["efi_default"]
    efi_bytes = efi_path.read_bytes()
    assert efi_bytes[0x38:0x3C] == b"ARM\x64", f"Invalid ARM64 Image header in {efi_path}"

    wr_path = Path(args.winram) if args.winram else None
    wr_size = wr_path.stat().st_size if wr_path else None
    mtp_fw_path = Path(args.mtp_fw) if args.mtp_fw else None
    mtp_fw_size = mtp_fw_path.stat().st_size if (mtp_fw_path and mtp_fw_path.exists()) else 0

    layout = compute_dynamic_ram_layout(
        phys_base=ba.phys_base,
        mem_size=ba.mem_size,
        heap_top=u.heap_top,
        fb_width=fb_w,
        fb_height=fb_h,
        fb_stride=fb_stride,
        hw_fb_base=hw_fb_base,
        fb_depth=ba.video.depth,
        ram_gb=args.ram_gb,
        direct_fb=args.direct_fb,
        winram_size=wr_size,
        mtp_fw_size=mtp_fw_size,
        top_of_kernel_data=int(getattr(ba, "top_of_kernel_data", 0)),
    )

    guest_ram_base = layout["guest_ram_base"]
    guest_ram_size = layout["guest_ram_size"]
    fb_base = layout["fb_base"]
    fb_size = layout["fb_size"]
    use_shadow_fb = layout["use_shadow_fb"]
    fw_addr = layout["fw_addr"]
    ramdisk_base = layout["ramdisk_base"]
    ramdisk_total = layout["ramdisk_total"]

    print(
        f"[M4-L2b] SoC={soc} EFI={efi_path.name} guest_ram=0x{guest_ram_base:x}+0x{guest_ram_size:x} "
        f"({guest_ram_size / GIB:.2f} GiB), fb=0x{fb_base:x}+0x{fb_size:x} ({fb_w}x{fb_h})"
    )
    p.request(P_HEAPBLOCK_SET_LIMIT, guest_ram_base)

    efi_load_addr = guest_ram_base + 0x00200000
    dtb_load_addr = guest_ram_base + 0x01000000

    if wr_path is not None and ramdisk_base is not None and ramdisk_total is not None:
        trailer_addr = ramdisk_base + ramdisk_total - 4096
        wr_data = wr_path.read_bytes()
        trailer = build_wramdsk1_trailer(wr_data)
        print(f"[M4-L3] Uploading {wr_path.name} ({len(wr_data) // MIB} MiB) -> 0x{ramdisk_base:x}...")
        prev_timeout = iface.dev.timeout
        iface.dev.timeout = 15.0
        slice_sz = 256 * 1024
        for off in range(0, len(wr_data), slice_sz):
            iface.writemem(ramdisk_base + off, wr_data[off : off + slice_sz], False)
        iface.writemem(trailer_addr, trailer, False)
        iface.dev.timeout = prev_timeout
        p.dc_cvau(ramdisk_base, ramdisk_total)

    hv_flags = resolve_hv_win_flags(args)
    enable_ans_uefi = bool((hv_flags & HV_WIN_FLAG_ANS) and (not args.winram or args.ans_uefi))
    enable_tpm = bool(hv_flags & HV_WIN_FLAG_VTPM)

    dtb_bytes = build_guest_dtb(
        soc=soc,
        guest_ram_base=guest_ram_base,
        guest_ram_size=guest_ram_size,
        fb_base=fb_base,
        fb_w=fb_w,
        fb_h=fb_h,
        fb_stride=fb_stride,
        ramdisk_base=ramdisk_base,
        ramdisk_size=ramdisk_total,
        enable_ans_uefi=enable_ans_uefi,
        enable_tpm=enable_tpm,
        serial_number=serial_number,
    )
    (run_dir / "guest.dtb").write_bytes(dtb_bytes)

    u.compressed_writemem(efi_load_addr, efi_bytes, True)
    p.dc_cvau(efi_load_addr, len(efi_bytes))
    p.ic_ivau(efi_load_addr, len(efi_bytes))

    iface.writemem(dtb_load_addr, dtb_bytes)
    p.dc_cvau(dtb_load_addr, len(dtb_bytes))

    p.hv_init()
    PTE_HW_NORMAL = (1 << 10) | (3 << 8) | (3 << 6) | (15 << 2) | 1
    PTE_HW_NORMAL_NC = (1 << 10) | (3 << 8) | (3 << 6) | (5 << 2) | 1

    p.hv_map(guest_ram_base, guest_ram_base | PTE_HW_NORMAL, guest_ram_size, 1)
    if ramdisk_base is not None and ramdisk_total is not None:
        p.hv_map(ramdisk_base, ramdisk_base | PTE_HW_NORMAL, ramdisk_total, 1)
    p.hv_map(fb_base, fb_base | (PTE_HW_NORMAL_NC if use_shadow_fb else PTE_HW_NORMAL), fb_size, 1)

    if use_shadow_fb:
        rc_fb = p.request(P_HV_WIN_FB_SHADOW, fb_base, hw_fb_base, fb_w, fb_h, fb_stride)
        if rc_fb != 0:
            print(f"[M4-L2b] ERROR: P_HV_WIN_FB_SHADOW failed (rc={rc_fb})")
            return 1
    else:
        p.request(P_HV_WIN_FB_SHADOW, 0, 0, 0, 0, 0)

    if (hv_flags & HV_WIN_FLAG_MTP) and mtp_fw_path and mtp_fw_path.exists():
        fw_bytes = mtp_fw_path.read_bytes()
        iface.writemem(fw_addr, fw_bytes)
        p.dc_cvau(fw_addr, len(fw_bytes))
        p.request(P_HV_WIN_MTP_FW, fw_addr, len(fw_bytes))

    if hasattr(iface, "dev") and hasattr(iface.dev, "timeout"):
        iface.dev.timeout = 20.0
    rc = p.request(P_HV_WIN_INIT, hv_flags)
    print(f"[M4-L2b] P_HV_WIN_INIT (flags=0x{hv_flags:x}) returned: {rc}")
    if rc != 0:
        return 1

    u.msr(m["SCTLR_EL12"], 0x30D00800)
    u.msr(m["TTBR0_EL12"], 0)
    u.msr(m["TTBR1_EL12"], 0)
    u.msr(m["TCR_EL12"], 0)
    u.msr(m["MAIR_EL12"], 0)
    u.msr(m["VBAR_EL12"], 0)
    u.msr(m["CPACR_EL12"], 0x300000)
    u.msr(m["CNTV_CTL_EL02"], 0)
    u.msr(m["CNTP_CTL_EL02"], 0)
    u.msr(m["CNTVOFF_EL2"], 0)

    print(f"[M4-L2b] Starting EL1 guest @ 0x{efi_load_addr:x} (x0=0x{dtb_load_addr:x})...")
    with open(log_path, "w", encoding="utf-8", errors="replace") as logf:
        iface.tty_log = logf
        iface.dev.timeout = max(float(args.timeout), 5.0)
        try:
            p.hv_start(efi_load_addr, dtb_load_addr, 0, 0, 0)
        except Exception as exc:
            logf.write(f"\n[M4-L2b] hv_start returned/event: {exc}\n")
        iface.tty_log = None

    print(f"[M4-L2b] Live capture saved to {log_path}")
    return 0


def cmd_adt_dump(args: argparse.Namespace) -> int:
    out_path = getattr(args, "output", None) or getattr(args, "adt_dump", None)
    if not out_path:
        raise ValueError("--adt-dump / --output path is required")
    assert_safe_output_path(out_path, "adt-dump")
    iface, _p, u = open_proxy(args.dev, heap_size=16 * MIB, m1n1_heap=32 * MIB)
    dump_live_adt(iface, u.ba, out_path)
    return 0


def cmd_render_dts(args: argparse.Namespace) -> int:
    is_pro_or_max = args.soc.startswith("t6041") or args.soc.startswith("t6040")
    dts = render_guest_dts(
        soc=args.soc,
        guest_ram_base=M4_PHYS_BASE_DEFAULT + 0x10000000,
        guest_ram_size=int(round(float(args.ram_gb) * GIB)),
        fb_base=M4_PHYS_BASE_DEFAULT + 0x3FE000000,
        fb_w=3456 if is_pro_or_max else 3024,
        fb_h=2234 if is_pro_or_max else 1964,
        fb_stride=(3456 if is_pro_or_max else 3024) * 4,
        enable_ans_uefi=args.ans_uefi,
        enable_tpm=args.enable_tpm,
        serial_number=args.serial,
    )
    if args.output:
        assert_safe_output_path(args.output, "dts output").write_text(dts, encoding="utf-8")
    else:
        sys.stdout.write(dts)
    return 0


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="RAM-only USB-C loader for Apple M4 family (T8132 M4 / T6040 M4 Pro / T6041 M4 Max)."
    )
    ap.add_argument("--dev", default="/dev/cu.usbmodemM4PROXY1")
    ap.add_argument(
        "--adt-dump",
        default=None,
        help="Dump live binary ADT + soc_profiles summary in 1 command (standalone or during boot-uefi)",
    )
    sub = ap.add_subparsers(dest="cmd", required=False)

    c1 = sub.add_parser("chainload")
    c1.add_argument("--macho", default=str(DEFAULT_MACHO))

    c2 = sub.add_parser("boot-uefi")
    c2.add_argument(
        "--soc",
        choices=("auto", "t8132", "t6040", "t6040-12c", "t6041", "t6041-14c"),
        default="auto",
    )
    c2.add_argument("--efi", default=None, help="UEFI .fd path (defaults per --soc)")
    c2.add_argument("--winram", default=None, help="Optional winram.img path for L3")
    c2.add_argument("--flags", type=lambda s: int(s, 0), default=0)
    c2.add_argument("--enable-tpm", action="store_true")
    c2.add_argument("--media", action="store_true")
    c2.add_argument("--ane", action="store_true")
    c2.add_argument(
        "--enable-vgic-direct-icc",
        action="store_true",
        help="Set opt-in HV_WIN_FLAG_VGIC_DIRECT_ICC (0x02000000)",
    )
    c2.add_argument(
        "--adt-dump",
        dest="boot_adt_dump",
        default=None,
        help="Also dump live binary ADT + soc_profiles summary before booting UEFI",
    )
    c2.add_argument("--ram-gb", type=str, default="8")
    c2.add_argument("--ans-uefi", action="store_true")
    c2.add_argument("--mtp-fw", default=None)
    c2.add_argument("--direct-fb", action="store_true")
    c2.add_argument("--serial", default=None)
    c2.add_argument("--timeout", type=int, default=20)
    c2.add_argument("--label", default="m4-selftest")

    c3 = sub.add_parser("render-dts")
    c3.add_argument(
        "--soc",
        choices=("t8132", "t6040", "t6040-12c", "t6041", "t6041-14c"),
        default="t6041",
    )
    c3.add_argument("--ram-gb", type=str, default="16")
    c3.add_argument("--ans-uefi", action="store_true")
    c3.add_argument("--enable-tpm", action="store_true")
    c3.add_argument("--serial", default=None)
    c3.add_argument("--output", "-o", default=None)

    c4 = sub.add_parser("adt-dump")
    c4.add_argument("--output", "-o", required=True, help="Output path for binary ADT dump")

    sub.add_parser("exit-guest")
    sub.add_parser("cold-reboot")
    return ap


def main(argv: list[str] | None = None) -> int:
    _assert_no_m1n1_setup()
    ap = build_arg_parser()
    args = ap.parse_args(argv)
    if args.cmd is None:
        if args.adt_dump:
            return cmd_adt_dump(args)
        ap.error("a subcommand or --adt-dump <path> is required")
    if args.cmd == "adt-dump":
        return cmd_adt_dump(args)
    if args.cmd == "render-dts":
        return cmd_render_dts(args)
    if args.cmd == "chainload":
        return cmd_chainload(args)
    if args.cmd == "exit-guest":
        safe_dev = assert_safe_tty(args.dev)
        m = _import_m1n1()
        iface = m["UartInterface"](device=safe_dev, debug=False)
        iface.dev.timeout = 2.0
        _drain_serial(iface)
        iface.nop()
        p = m["M1N1Proxy"](iface, debug=False)
        p.exit(3)
        return 0
    if args.cmd == "cold-reboot":
        safe_dev = assert_safe_tty(args.dev)
        _, p, _ = open_proxy(safe_dev)
        p.reboot()
        return 0
    return cmd_boot_uefi(args)


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""
Gate-0 Read-Only M2 (T8112 / Mac14,2) AGX G14G GPU Hardware & Firmware Probe.

Strictly READ-ONLY and RAM-only:
  - NEVER imports `m1n1.setup` or `m1n1.hw.pmu` (enforced by AST + runtime sys.modules guard).
  - NEVER performs PMU writes, NVRAM writes, disk writes, or destructive MMIO writes.
  - NEVER reads SGX fuse/ID MMIO registers unless `ps_gfx` is ALREADY powered/clocked
    (`ACTUAL == 0xF`, `RESET == 0`, `DEV_DISABLE == 0`).
  - Only allows `/dev/cu.usbmodem*` serial devices in live mode.

Modes:
  Live over m1n1 proxy:
      python3 bringup/m2_agx_probe.py --json-out /tmp/m2_agx_gate0.json
  Offline against a captured ADT binary dump (zero external deps):
      python3 bringup/m2_agx_probe.py --adt-dump /Volumes/w11-dev/cache/mac14_2_adt_live.bin
  Offline synthetic mock (for host testing before M2 reconnects):
      python3 bringup/m2_agx_probe.py --mock --json-out /tmp/m2_agx_mock.json
"""
from __future__ import annotations

import argparse
import datetime as dt
import glob
import json
import os
import re
import stat
import struct
import sys
from dataclasses import dataclass, field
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

# PMGR power-state register bitfields (m1n1 src/pmgr.c & proxyclient/m1n1/hw/pmgr.py)
PMGR_PS_ACTIVE = 0xF
PMGR_PS_CLKGATE = 0x4
PMGR_PS_PWRGATE = 0x0
PMGR_FLAG_VIRTUAL = 0x10
PMGR_DEVICE_STRUCT_SIZE = 48  # 0x30 bytes (struct pmgr_device in m1n1/src/pmgr.c)

# Expected G14G (T8112) vs G14X (T6020) V13.5 initdata sizes from m1n1 Rust/Python builders
G14G_V13_5_INITDATA_SIZES = {
    "hw_data_a": {"payload_size": 0x421C, "map_size": 0x8000},
    "hw_data_b": {"payload_size": 0x1884, "map_size": 0x4000},
    "globals": {"payload_size": 0x12394, "map_size": 0x14000},
}
G14X_V13_5_INITDATA_SIZES = {
    "hw_data_a": {"payload_size": 0x6C34, "map_size": 0x8000},
    "hw_data_b": {"payload_size": 0x1884, "map_size": 0x4000},
    "globals": {"payload_size": 0x1715C, "map_size": 0x18000},
}

# Canonical iBoot / mBoot -> (macos_version, abi_tag) table sourced from m1n1/src/firmware.c
IBOOT_VERSION_TABLE: dict[str, tuple[str, str]] = {
    # macOS 12.x
    "iBoot-7429.30.65": ("12.0", "V12_0"),
    "iBoot-7429.41.5": ("12.0.1", "V12_0_1"),
    "iBoot-7429.61.2": ("12.1", "V12_1"),
    "iBoot-7429.81.3": ("12.2", "V12_2"),
    "iBoot-7459.100.487.115.1": ("12.3 beta", "V12_3B1"),
    "iBoot-7459.100.494.121.1": ("12.3 beta2", "V12_3B2"),
    "iBoot-7459.100.504.0.1": ("12.3 beta3", "V12_3B3"),
    "iBoot-7459.101.2": ("12.3", "V12_3"),
    "iBoot-7459.101.3": ("12.3.1", "V12_3_1"),
    "iBoot-7459.121.3": ("12.4", "V12_4"),
    "iBoot-7459.141.1": ("12.5", "V12_5"),
    "iBoot-7459.141.1.700.1": ("12.6.8", "V12_6_8"),
    "iBoot-7459.141.1.701.1": ("12.7.1", "V12_7_1"),
    # macOS 13.0 .. 13.4
    "iBoot-8419.41.10": ("13.0", "V13_0"),
    "iBoot-8419.60.44": ("13.1", "V13_1"),
    "iBoot-8419.80.7": ("13.2", "V13_2"),
    "iBoot-8422.100.650": ("13.3", "V13_3"),
    "iBoot-8422.121.1": ("13.4", "V13_4"),
    "iBoot-8422.121.3.1.1": ("13.4.1", "V13_4_1"),
    # macOS 13.5 family (m1n1/src/kboot_gpu.c aliases V13_5B4 & V13_6_1 -> V13_5)
    "iBoot-8422.140.50.0.2": ("13.5 beta4", "V13_5B4"),
    "iBoot-8422.141.1": ("13.5 beta5", "V13_5B5"),
    "iBoot-8422.141.2": ("13.5", "V13_5"),
    "iBoot-8422.141.2.700.1": ("13.6.1", "V13_6_1"),
    # macOS 14.x
    "iBoot-10151.1.1": ("14.0", "V14_0"),
    "iBoot-10151.41.12": ("14.1", "V14_1"),
    "iBoot-10151.61.4": ("14.2", "V14_2"),
    "iBoot-10151.81.1": ("14.3", "V14_3"),
    "iBoot-10151.101.3": ("14.4", "V14_4"),
    "iBoot-10151.121.1": ("14.5", "V14_5"),
    "iBoot-10151.140.19": ("14.6", "V14_6"),
    "iBoot-10151.140.19.700.2": ("14.7", "V14_7"),
    # macOS 15.x
    "iBoot-11881.1.1": ("15.0", "V15_0"),
    "iBoot-11881.41.5": ("15.1", "V15_1"),
    "iBoot-11881.61.3": ("15.2", "V15_2"),
    "iBoot-11881.81.2": ("15.3", "V15_3"),
    "iBoot-11881.81.4": ("15.3.1", "V15_3_1"),
    "iBoot-11881.101.1": ("15.4", "V15_4"),
    "iBoot-11881.121.1": ("15.5", "V15_5"),
    "iBoot-11881.140.96": ("15.6", "V15_6"),
    # macOS 26.x / 27.x (Tahoe / newer)
    "iBoot-13822.1.2": ("26.0", "V26_0"),
    "iBoot-13822.41.1": ("26.1", "V26_1"),
    "iBoot-13822.61.10": ("26.2", "V26_2"),
    "iBoot-13822.81.10": ("26.3", "V26_3"),
    "mBoot-18000.101.7": ("26.4", "V26_4"),
    "mBoot-18000.121.3": ("26.5.2", "V26_5_2"),
    "mBoot-18000.161.9": ("26.6", "V26_6"),
    "mBoot-20457.1.29": ("27.0", "V27_0"),
    "mBoot-20457.41.3": ("27.2", "V27_2"),
}

# T8112 / G14G safe read-only SGX ID & fuse register offsets relative to sgx reg[0]
SGX_SAFE_REGS_G14G: dict[str, int] = {
    "CORE_MASK_0": 0xD01500,
    "ID_00_VERSION": 0xD04000,
    "ID_04": 0xD04004,
    "ID_08": 0xD04008,
    "ID_0C": 0xD0400C,
    "ID_10_COUNTS_1": 0xD04010,
    "ID_14_COUNTS_2": 0xD04014,
    "ID_18": 0xD04018,
    "ID_1C": 0xD0401C,
    "ID_8024": 0xD08024,
}

SGX_SAFE_REGS_G14X: dict[str, int] = {
    "CORE_MASK_0": 0xE01500,
    "CORE_MASK_1": 0xE01504,
    "CORE_MASK_2": 0xE01508,
    "ID_00_VERSION": 0xD04000,
    "ID_04": 0xD04004,
    "ID_08": 0xD04008,
    "ID_0C": 0xD0400C,
    "ID_10_COUNTS_1": 0xD04010,
    "ID_14_COUNTS_2": 0xD04014,
    "ID_18": 0xD04018,
    "ID_1C": 0xD0401C,
    "ID_8024": 0xD08024,
}


def _assert_no_m1n1_setup() -> None:
    """Runtime Check-12 guard: banned PMU-writing modules must never be loaded."""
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


def _assert_safe_output_path(path: Path) -> Path:
    norm = os.path.normpath(str(path))
    if norm == "/dev" or norm.startswith("/dev/"):
        raise ValueError(f"REFUSED device path for output: {path}")
    return path


# ---------------------------------------------------------------------------
# Pure-Python stdlib Apple Device Tree (ADT) binary parser & serializer
# ---------------------------------------------------------------------------

@dataclass
class AdtNode:
    """Lightweight stdlib representation of an Apple Device Tree (ADT) node."""

    name: str
    properties: dict[str, bytes] = field(default_factory=dict)
    children: list["AdtNode"] = field(default_factory=list)
    parent: "AdtNode | None" = field(default=None, repr=False)

    def get_child(self, name: str) -> "AdtNode | None":
        for child in self.children:
            if child.name == name:
                return child
        return None

    def find(self, path: str) -> "AdtNode | None":
        if path in ("", "/"):
            return self
        parts = [p for p in path.strip("/").split("/") if p]
        cur: AdtNode | None = self
        for part in parts:
            if cur is None:
                return None
            cur = cur.get_child(part)
        return cur

    def prop_bytes(self, key: str) -> bytes | None:
        return self.properties.get(key)

    def prop_str(self, key: str) -> str | None:
        raw = self.properties.get(key)
        if raw is None:
            return None
        text = raw.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
        cleaned = "".join(ch for ch in text if 0x20 <= ord(ch) <= 0x7E).strip()
        return cleaned or None

    def prop_str_list(self, key: str) -> list[str]:
        raw = self.properties.get(key)
        if not raw:
            return []
        out: list[str] = []
        for chunk in raw.split(b"\x00"):
            if not chunk:
                continue
            s = chunk.decode("ascii", errors="ignore").strip()
            if s:
                out.append(s)
        return out

    def prop_u32(self, key: str, default: int | None = None) -> int | None:
        raw = self.properties.get(key)
        if raw is None or len(raw) < 4:
            return default
        return struct.unpack_from("<I", raw, 0)[0]

    def prop_u64(self, key: str, default: int | None = None) -> int | None:
        raw = self.properties.get(key)
        if raw is None:
            return default
        if len(raw) >= 8:
            return struct.unpack_from("<Q", raw, 0)[0]
        if len(raw) >= 4:
            return struct.unpack_from("<I", raw, 0)[0]
        return default

    def prop_u32_list(self, key: str) -> list[int]:
        raw = self.properties.get(key)
        if not raw or len(raw) < 4:
            return []
        count = len(raw) // 4
        return list(struct.unpack_from(f"<{count}I", raw, 0))

    def prop_u64_list(self, key: str) -> list[int]:
        raw = self.properties.get(key)
        if not raw or len(raw) < 8:
            return []
        count = len(raw) // 8
        return list(struct.unpack_from(f"<{count}Q", raw, 0))

    def address_cells(self) -> int:
        return self.prop_u32("#address-cells", 2) or 2

    def size_cells(self) -> int:
        return self.prop_u32("#size-cells", 2) or 2

    def _read_cells(self, buf: bytes, off: int, cells: int) -> tuple[int, int]:
        if cells == 1:
            return struct.unpack_from("<I", buf, off)[0], off + 4
        if cells == 2:
            return struct.unpack_from("<Q", buf, off)[0], off + 8
        if cells == 3:
            c0, c1, c2 = struct.unpack_from("<3I", buf, off)
            # Match m1n1/adt.py PCIe 3-cell little-endian convention
            return (c0 << 64) | (c2 << 32) | c1, off + 12
        val = 0
        for idx in range(cells):
            val |= struct.unpack_from("<I", buf, off + idx * 4)[0] << (32 * idx)
        return val, off + 4 * cells

    def translate_addr(self, addr: int) -> int:
        """Translate a child bus address upward through ancestor `ranges` tables."""
        node: AdtNode | None = self
        while node is not None:
            raw_ranges = node.prop_bytes("ranges")
            if raw_ranges is None:
                break
            child_ac = node.address_cells()
            parent_ac = node.parent.address_cells() if node.parent is not None else 2
            child_sc = node.size_cells()
            entry_bytes = (child_ac + parent_ac + child_sc) * 4
            if entry_bytes > 0 and len(raw_ranges) >= entry_bytes:
                off = 0
                while off + entry_bytes <= len(raw_ranges):
                    bus_addr, off = node._read_cells(raw_ranges, off, child_ac)
                    parent_addr, off = node._read_cells(raw_ranges, off, parent_ac)
                    size, off = node._read_cells(raw_ranges, off, child_sc)
                    if bus_addr <= addr < (bus_addr + size):
                        addr = (addr - bus_addr) + parent_addr
                        break
            node = node.parent
        return addr

    def get_regs(self) -> list[tuple[int, int]]:
        """Return translated (phys_base, size) tuples from `reg` property."""
        raw = self.prop_bytes("reg")
        if not raw:
            return []
        ac = self.parent.address_cells() if self.parent is not None else 2
        sc = self.parent.size_cells() if self.parent is not None else 2
        entry_bytes = (ac + sc) * 4
        if entry_bytes == 0:
            return []
        regs: list[tuple[int, int]] = []
        off = 0
        while off + entry_bytes <= len(raw):
            bus_addr, off = self._read_cells(raw, off, ac)
            size, off = self._read_cells(raw, off, sc)
            phys = self.parent.translate_addr(bus_addr) if self.parent is not None else bus_addr
            regs.append((phys, size))
        return regs


def parse_adt_binary(data: bytes) -> AdtNode:
    """Parse raw Apple Device Tree (ADT) binary bytes using Python stdlib only."""
    mv = memoryview(data)
    total = len(mv)

    def _parse_node(offset: int, parent: AdtNode | None) -> tuple[AdtNode, int]:
        if offset + 8 > total:
            raise ValueError(f"Truncated ADT node header at offset {offset:#x}")
        prop_count, child_count = struct.unpack_from("<II", mv, offset)
        offset += 8
        props: dict[str, bytes] = {}
        for _ in range(prop_count):
            if offset + 36 > total:
                raise ValueError(f"Truncated ADT property header at offset {offset:#x}")
            raw_name = bytes(mv[offset : offset + 32])
            name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
            raw_size = struct.unpack_from("<I", mv, offset + 32)[0]
            offset += 36
            size = raw_size & 0x7FFFFFFF
            if offset + size > total:
                raise ValueError(
                    f"Truncated ADT property {name!r} value (need {size}B at {offset:#x}, total={total:#x})"
                )
            props[name] = bytes(mv[offset : offset + size])
            offset += (size + 3) & ~3

        node_name_raw = props.get("name", b"")
        node_name = node_name_raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        node = AdtNode(name=node_name, properties=props, parent=parent)
        for _ in range(child_count):
            child, offset = _parse_node(offset, node)
            node.children.append(child)
        return node, offset

    root, _ = _parse_node(0, None)
    return root


def build_adt_binary(node: AdtNode) -> bytes:
    """Serialize an AdtNode tree into Apple Device Tree binary format (for tests/fixtures)."""
    parts: list[bytes] = [struct.pack("<II", len(node.properties), len(node.children))]
    for key, val in node.properties.items():
        name_b = key.encode("ascii")[:32].ljust(32, b"\x00")
        parts.append(name_b)
        parts.append(struct.pack("<I", len(val)))
        parts.append(val)
        pad = (-len(val)) & 3
        if pad:
            parts.append(b"\x00" * pad)
    for child in node.children:
        parts.append(build_adt_binary(child))
    return b"".join(parts)


# ---------------------------------------------------------------------------
# Gate-0 Firmware ABI classification
# ---------------------------------------------------------------------------

def _infer_macos_from_iboot(iboot_str: str) -> tuple[str | None, str | None]:
    """Resolve iBoot/mBoot version string into (macos_version, abi_tag)."""
    cleaned = iboot_str.strip()
    if not cleaned:
        return None, None
    if cleaned in IBOOT_VERSION_TABLE:
        return IBOOT_VERSION_TABLE[cleaned]

    # Numeric fallback by iBoot / mBoot major branch (matching Apple iBoot series)
    m = re.match(r"^(iBoot|mBoot)-(\d+)(?:\.(\d+))?(?:\.(\d+))?", cleaned)
    if m:
        prefix = m.group(1)
        major = int(m.group(2))
        minor = int(m.group(3) or 0)
        if prefix == "mBoot":
            if major >= 20457:
                return "27.x", "V27_X"
            if major >= 18000:
                return "26.4+", "V26_4_PLUS"
            return "26.x+", "V26_PLUS"
        if major == 7429:
            return "12.0-12.2", "V12_X"
        if major == 7459:
            if 100 <= minor <= 101:
                return "12.3", "V12_3"
            if 120 <= minor <= 121:
                return "12.4", "V12_4"
            return "12.5+", "V12_5_PLUS"
        if major == 8419:
            return "13.0-13.2", "V13_0_TO_13_2"
        if major == 8422:
            if 100 <= minor <= 101:
                return "13.3", "V13_3"
            if 120 <= minor <= 121:
                return "13.4", "V13_4"
            if 140 <= minor <= 141:
                return "13.5", "V13_5"
            return "13.x", "V13_X"
        if major == 10151:
            return "14.x", "V14_X"
        if major == 11881:
            return "15.x", "V15_X"
        if major >= 13822:
            return "26.x", "V26_X"
        if major < 7429:
            return "11.x", "V11_X"

    # Explicit macOS version string (e.g. "13.5", "12.3.1", "14.6", "15.2", "V13_5")
    mv = re.search(r"\bV?(\d{2})[._](\d+)(?:[._](\d+))?\b", cleaned)
    if mv:
        maj = int(mv.group(1))
        minv = int(mv.group(2))
        patch = mv.group(3)
        ver_str = f"{maj}.{minv}" + (f".{patch}" if patch is not None else "")
        return ver_str, f"V{maj}_{minv}"

    return None, None


def classify_firmware_abi(
    firmware_version: str | None = None,
    *,
    os_version: str | None = None,
    iboot_version: str | None = None,
    os_firmware: str | None = None,
    system_firmware_version: str | None = None,
) -> dict[str, Any]:
    """Classify AGX firmware struct ABI against known m1n1/Glass/Mesa targets.

    Priority for OS/AGX firmware ABI is `/chosen/firmware-version` (`os_firmware`),
    then `iboot_version`, then `os_version`. Note that `system_firmware_version`
    (SFR / mBoot) is recorded separately because Apple Silicon boots AGX `gfxf`
    using the OS stub `firmware-version` (`iBoot-*`), NOT the SFR `mBoot-*` version.
    """
    candidates = [
        ("os_firmware", os_firmware),
        ("firmware-version", firmware_version),
        ("iboot-version", iboot_version),
        ("os-version", os_version),
    ]
    selected_source: str | None = None
    selected_raw: str | None = None
    for src_name, val in candidates:
        if val and str(val).strip():
            selected_source = src_name
            selected_raw = str(val).strip()
            break

    sfr_macos, sfr_tag = (
        _infer_macos_from_iboot(system_firmware_version)
        if system_firmware_version
        else (None, None)
    )

    if not selected_raw:
        return {
            "verdict": "RED/ACTION",
            "status": "RED",
            "source": None,
            "raw_version": None,
            "macos_version": None,
            "abi_tag": "UNKNOWN",
            "compat_abi": None,
            "initdata_builder": None,
            "system_firmware_version": system_firmware_version,
            "system_firmware_macos": sfr_macos,
            "reason": (
                "RED/ACTION: Missing /chosen firmware-version / os-version / iboot-version "
                "— cannot verify AGX FW struct ABI!"
            ),
        }

    macos_ver, abi_tag = _infer_macos_from_iboot(selected_raw)
    if not macos_ver:
        return {
            "verdict": "RED/ACTION",
            "status": "RED",
            "source": selected_source,
            "raw_version": selected_raw,
            "macos_version": None,
            "abi_tag": "UNKNOWN",
            "compat_abi": None,
            "initdata_builder": None,
            "system_firmware_version": system_firmware_version,
            "system_firmware_macos": sfr_macos,
            "reason": (
                f"RED/ACTION: Unrecognized firmware string {selected_raw!r} — cannot confirm "
                "AGX 13.5 struct ABI compatibility!"
            ),
        }

    # Parse numeric major/minor from macos_ver
    mm = re.match(r"^(\d+)\.(\d+|x)", macos_ver)
    maj = int(mm.group(1)) if mm else 0
    min_raw = mm.group(2) if mm else "0"
    min_num = int(min_raw) if min_raw.isdigit() else -1

    # GREEN: 13.5 (incl. 13.5b4/13.5b5/13.6.1 which kboot_gpu.c aliases to V13_5)
    if abi_tag in ("V13_5", "V13_5B4", "V13_5B5", "V13_6_1") or (maj == 13 and min_num in (5, 6)):
        return {
            "verdict": "GREEN",
            "status": "GREEN",
            "source": selected_source,
            "raw_version": selected_raw,
            "macos_version": macos_ver,
            "abi_tag": abi_tag or "V13_5",
            "compat_abi": "13.5",
            "initdata_builder": "InitDataBuilderG14V13_5",
            "system_firmware_version": system_firmware_version,
            "system_firmware_macos": sfr_macos,
            "reason": (
                "GREEN: Direct match for m1n1 InitDataBuilderG14V13_5 + "
                "Glass/AppleAgxWddm + mesa (unified-windows)!"
            ),
        }

    # YELLOW: 12.3 (exact legacy branch)
    if abi_tag in ("V12_3", "V12_3_1", "V12_3B1", "V12_3B2", "V12_3B3") or (maj == 12 and min_num == 3):
        return {
            "verdict": "YELLOW",
            "status": "YELLOW",
            "source": selected_source,
            "raw_version": selected_raw,
            "macos_version": macos_ver,
            "abi_tag": abi_tag or "V12_3",
            "compat_abi": "12.3",
            "initdata_builder": "InitDataBuilderG13V12_3 (needs 13.5 stub OS for G14G)",
            "system_firmware_version": system_firmware_version,
            "system_firmware_macos": sfr_macos,
            "reason": "YELLOW: Legacy 12.3 firmware (needs 13.5 stub OS or V12_3 initdata).",
        }

    # YELLOW: Other pre-13.5 versions (12.4..12.7, 13.0..13.4)
    if maj < 13 or (maj == 13 and 0 <= min_num < 5):
        builder = "InitDataBuilderG14V12_4" if (maj == 12 and min_num == 4) else None
        return {
            "verdict": "YELLOW",
            "status": "YELLOW",
            "source": selected_source,
            "raw_version": selected_raw,
            "macos_version": macos_ver,
            "abi_tag": abi_tag or f"V{maj}_{min_raw}",
            "compat_abi": macos_ver,
            "initdata_builder": builder,
            "system_firmware_version": system_firmware_version,
            "system_firmware_macos": sfr_macos,
            "reason": (
                f"YELLOW: Pre-13.5 firmware ({macos_ver} / {selected_raw}) — "
                "install 13.5 stub OS (iBoot-8422.141.2) for Glass/AppleAgxWddm + InitDataBuilderG14V13_5."
            ),
        }

    # RED/ACTION: 14.x+ / 15.x+ / 26.x+ / 27.x+
    return {
        "verdict": "RED/ACTION",
        "status": "RED",
        "source": selected_source,
        "raw_version": selected_raw,
        "macos_version": macos_ver,
        "abi_tag": abi_tag or f"V{maj}_PLUS",
        "compat_abi": None,
        "initdata_builder": None,
        "system_firmware_version": system_firmware_version,
        "system_firmware_macos": sfr_macos,
        "reason": (
            f"RED/ACTION: Firmware ABI ({macos_ver} / {selected_raw}) newer than 13.5 "
            "(needs Asahi 13.5 stub OS / IPSW bootstub for AGX FW struct ABI compatibility, "
            "OR updated V14+ initdata!)."
        ),
    }


# ---------------------------------------------------------------------------
# ADT Extraction: /chosen, /product, /arm-io/sgx, /arm-io/gfx-asc, /arm-io/pmgr
# ---------------------------------------------------------------------------

def _hex(val: int | None) -> str | None:
    return hex(val) if isinstance(val, int) else None


def parse_platform_info(adt: AdtNode, boot_args: dict[str, Any] | None = None) -> dict[str, Any]:
    chosen = adt.find("/chosen")
    product = adt.find("/product")

    chip_id = chosen.prop_u32("chip-id") if chosen else None
    board_id = chosen.prop_u32("board-id") if chosen else None
    dram_base = chosen.prop_u64("dram-base") if chosen else None
    dram_size = chosen.prop_u64("dram-size") if chosen else None

    # Firmware fields from /chosen (plus optional live m1n1 boot_args / os_firmware)
    fw_ver = chosen.prop_str("firmware-version") if chosen else None
    sys_fw_ver = chosen.prop_str("system-firmware-version") if chosen else None
    os_ver = chosen.prop_str("os-version") if chosen else None
    iboot_ver = chosen.prop_str("iboot-version") if chosen else None
    os_fw_override = boot_args.get("os_firmware") if isinstance(boot_args, dict) else None
    if not iboot_ver and isinstance(boot_args, dict):
        iboot_ver = boot_args.get("iboot_version")

    fw_verdict = classify_firmware_abi(
        firmware_version=fw_ver,
        os_version=os_ver,
        iboot_version=iboot_ver,
        os_firmware=os_fw_override,
        system_firmware_version=sys_fw_ver,
    )

    return {
        "model": adt.prop_str("model"),
        "target_type": adt.prop_str("target-type"),
        "target_sub_type": adt.prop_str("target-sub-type"),
        "platform_name": adt.prop_str("platform-name"),
        "compatible": adt.prop_str_list("compatible"),
        "regulatory_model_number": adt.prop_str("regulatory-model-number"),
        "serial_number": adt.prop_str("serial-number"),
        "product_name": product.prop_str("product-name") if product else None,
        "product_soc_name": product.prop_str("product-soc-name") if product else None,
        "graphics_featureset_class": product.prop_str("graphics-featureset-class") if product else None,
        "chip_id": chip_id,
        "chip_id_hex": _hex(chip_id),
        "board_id": board_id,
        "board_id_hex": _hex(board_id),
        "dram_base": dram_base,
        "dram_base_hex": _hex(dram_base),
        "dram_size": dram_size,
        "dram_size_gib": round(dram_size / (1024**3), 2) if isinstance(dram_size, int) and dram_size else None,
        "dram_type": chosen.prop_str("dram-type") if chosen else None,
        "firmware_version": fw_ver,
        "system_firmware_version": sys_fw_ver,
        "os_version": os_ver,
        "iboot_version": iboot_ver,
        "boot_args": boot_args or {},
        "firmware_abi": fw_verdict,
    }


def _parse_perf_states(sgx: AdtNode) -> dict[str, Any]:
    """Decode /arm-io/sgx OPP table (`perf-states`, `perf-states-sram`, or `perf-state-voltages`)."""
    raw_ps = sgx.prop_bytes("perf-states")
    raw_sram = sgx.prop_bytes("perf-states-sram")
    raw_volts = sgx.prop_bytes("perf-state-voltages")
    states: list[dict[str, Any]] = []

    if raw_ps and len(raw_ps) >= 8:
        count = len(raw_ps) // 8
        sram_entries: list[tuple[int, int]] = []
        if raw_sram and len(raw_sram) >= 8:
            scount = len(raw_sram) // 8
            for i in range(scount):
                sram_entries.append(struct.unpack_from("<II", raw_sram, i * 8))
        for i in range(count):
            freq_hz, volt_mv = struct.unpack_from("<II", raw_ps, i * 8)
            sram_mv = sram_entries[i][1] if i < len(sram_entries) else None
            states.append(
                {
                    "index": i,
                    "freq_hz": freq_hz,
                    "freq_mhz": round(freq_hz / 1_000_000.0, 2),
                    "volt_mv": volt_mv,
                    "sram_volt_mv": sram_mv,
                }
            )
    elif raw_volts and len(raw_volts) >= 4:
        for i, v in enumerate(sgx.prop_u32_list("perf-state-voltages")):
            states.append({"index": i, "freq_hz": None, "freq_mhz": None, "volt_mv": v, "sram_volt_mv": None})

    nonzero_freqs = [s["freq_hz"] for s in states if isinstance(s.get("freq_hz"), int) and s["freq_hz"] > 0]
    max_freq_hz = max(nonzero_freqs) if nonzero_freqs else None
    min_active_freq_hz = min(nonzero_freqs) if nonzero_freqs else None

    return {
        "perf_state_count": sgx.prop_u32("perf-state-count") or len(states),
        "gpu_num_perf_states": sgx.prop_u32("gpu-num-perf-states"),
        "perf_state_table_count": sgx.prop_u32("perf-state-table-count"),
        "min_active_freq_mhz": round(min_active_freq_hz / 1_000_000.0, 2) if min_active_freq_hz else None,
        "max_freq_mhz": round(max_freq_hz / 1_000_000.0, 2) if max_freq_hz else None,
        "max_freq_khz": (max_freq_hz // 1000) if max_freq_hz else None,
        "states": states,
    }


def _extract_region_pair(node: AdtNode, base_prop: str, size_prop: str, pair_prop: str | None = None) -> tuple[int | None, int | None]:
    """Read (base, size) from `<name>-base`/`<name>-size` or a 2x u64 `<name>` property."""
    base = node.prop_u64(base_prop)
    size = node.prop_u64(size_prop)
    if base is not None and size is not None:
        return base, size
    if pair_prop:
        pair = node.prop_u64_list(pair_prop)
        if len(pair) >= 2:
            return pair[0], pair[1]
    return base, size


def parse_sgx_node(adt: AdtNode, chip_id: int | None = None) -> dict[str, Any]:
    """Extract all 6 GPU DRAM carveouts, regs, interrupts, OPP table, and metadata from /arm-io/sgx."""
    sgx = adt.find("/arm-io/sgx")
    if sgx is None:
        return {"present": False, "error": "/arm-io/sgx node not found in ADT"}

    regs = [
        {"index": i, "base": base, "base_hex": hex(base), "size": size, "size_hex": hex(size)}
        for i, (base, size) in enumerate(sgx.get_regs())
    ]

    # Carveouts 1..3: iBoot-allocated UAT DRAM carveouts in /arm-io/sgx
    ttbs_base, ttbs_size = _extract_region_pair(sgx, "gpu-region-base", "gpu-region-size", "uat-ttbs")
    pt_base, pt_size = _extract_region_pair(sgx, "gfx-shared-region-base", "gfx-shared-region-size", "uat-pagetables")
    ho_base, ho_size = _extract_region_pair(sgx, "gfx-handoff-base", "gfx-handoff-size", "uat-handoff")

    # Carveouts 4..6: EL2/m1n1-allocated calibration blobs (hw-data-a, hw-data-b, globals)
    # Usually absent in raw iBoot ADT and allocated at top of RAM by EL2 kboot_gpu; check if pre-populated too.
    hwa_base, hwa_size = _extract_region_pair(sgx, "hw-data-a-base", "hw-data-a-size", "hw-cal-a")
    hwb_base, hwb_size = _extract_region_pair(sgx, "hw-data-b-base", "hw-data-b-size", "hw-cal-b")
    glb_base, glb_size = _extract_region_pair(sgx, "globals-base", "globals-size", "globals")

    is_g14x = chip_id in (0x6020, 0x6021, 0x6022)
    exp_sizes = G14X_V13_5_INITDATA_SIZES if is_g14x else G14G_V13_5_INITDATA_SIZES

    # Cross-check against /chosen/carveout-memory-map if available
    carveout_map_matches: dict[str, str] = {}
    cmap = adt.find("/chosen/carveout-memory-map")
    if cmap is not None:
        known_bases = {b: label for label, b in (
            ("uat-ttbs", ttbs_base),
            ("uat-pagetables", pt_base),
            ("uat-handoff", ho_base),
        ) if isinstance(b, int)}
        for k, raw_v in cmap.properties.items():
            if k.startswith("region-id-") and len(raw_v) >= 16:
                r_base, r_size = struct.unpack_from("<QQ", raw_v, 0)
                if r_base in known_bases:
                    carveout_map_matches[known_bases[r_base]] = f"{k} ({r_base:#x}, {r_size:#x})"

    ttbat_pfn = sgx.prop_u32("ttbat-phys-addr-base")
    ttbat_pfn_addr = (ttbat_pfn << 14) if ttbat_pfn is not None else None
    ttbat_pfn_consistent = (
        (ttbat_pfn_addr == ttbs_base) if (ttbat_pfn_addr is not None and ttbs_base is not None) else None
    )

    carveouts = {
        "uat-ttbs": {
            "adt_properties": ("gpu-region-base", "gpu-region-size"),
            "crs_role": "NTASI_AGX_RESOURCE_TTBS (index 2)",
            "stage2_attr": "Normal-Cacheable (WB) + EfiReservedMemoryType",
            "source": "iboot_adt" if ttbs_base is not None else "missing",
            "base": ttbs_base,
            "base_hex": _hex(ttbs_base),
            "size": ttbs_size,
            "size_hex": _hex(ttbs_size),
            "aligned_16k": (ttbs_base % 0x4000 == 0 and ttbs_size % 0x4000 == 0)
            if (ttbs_base is not None and ttbs_size is not None)
            else False,
            "carveout_map_ref": carveout_map_matches.get("uat-ttbs"),
        },
        "uat-pagetables": {
            "adt_properties": ("gfx-shared-region-base", "gfx-shared-region-size"),
            "crs_role": "NTASI_AGX_RESOURCE_PAGETABLES (index 3)",
            "stage2_attr": "Normal-Cacheable (WB) + EfiReservedMemoryType",
            "source": "iboot_adt" if pt_base is not None else "missing",
            "base": pt_base,
            "base_hex": _hex(pt_base),
            "size": pt_size,
            "size_hex": _hex(pt_size),
            "aligned_16k": (pt_base % 0x4000 == 0 and pt_size % 0x4000 == 0)
            if (pt_base is not None and pt_size is not None)
            else False,
            "carveout_map_ref": carveout_map_matches.get("uat-pagetables"),
        },
        "uat-handoff": {
            "adt_properties": ("gfx-handoff-base", "gfx-handoff-size"),
            "crs_role": "NTASI_AGX_RESOURCE_HANDOFF (index 4)",
            "stage2_attr": "Normal-Cacheable (WB) + EfiReservedMemoryType",
            "source": "iboot_adt" if ho_base is not None else "missing",
            "base": ho_base,
            "base_hex": _hex(ho_base),
            "size": ho_size,
            "size_hex": _hex(ho_size),
            "aligned_16k": (ho_base % 0x4000 == 0 and ho_size % 0x4000 == 0)
            if (ho_base is not None and ho_size is not None)
            else False,
            "carveout_map_ref": carveout_map_matches.get("uat-handoff"),
        },
        "hw-data-a": {
            "adt_properties": ("hw-cal-a (EL2 InitDataBuilderG14V13_5)",),
            "crs_role": "NTASI_AGX_RESOURCE_HWDATA_A (index 5)",
            "stage2_attr": "Normal-Cacheable (RO in KMD) + EfiReservedMemoryType",
            "source": "adt_prepopulated" if hwa_base is not None else "el2_allocated_at_boot",
            "base": hwa_base,
            "base_hex": _hex(hwa_base),
            "size": hwa_size if hwa_size is not None else exp_sizes["hw_data_a"]["map_size"],
            "size_hex": _hex(hwa_size if hwa_size is not None else exp_sizes["hw_data_a"]["map_size"]),
            "expected_v13_5_payload_size": exp_sizes["hw_data_a"]["payload_size"],
            "expected_v13_5_payload_hex": hex(exp_sizes["hw_data_a"]["payload_size"]),
            "expected_v13_5_map_size": exp_sizes["hw_data_a"]["map_size"],
            "expected_v13_5_map_hex": hex(exp_sizes["hw_data_a"]["map_size"]),
        },
        "hw-data-b": {
            "adt_properties": ("hw-cal-b (EL2 InitDataBuilderG14V13_5)",),
            "crs_role": "NTASI_AGX_RESOURCE_HWDATA_B (index 6)",
            "stage2_attr": "Normal-Cacheable (RO in KMD) + EfiReservedMemoryType",
            "source": "adt_prepopulated" if hwb_base is not None else "el2_allocated_at_boot",
            "base": hwb_base,
            "base_hex": _hex(hwb_base),
            "size": hwb_size if hwb_size is not None else exp_sizes["hw_data_b"]["map_size"],
            "size_hex": _hex(hwb_size if hwb_size is not None else exp_sizes["hw_data_b"]["map_size"]),
            "expected_v13_5_payload_size": exp_sizes["hw_data_b"]["payload_size"],
            "expected_v13_5_payload_hex": hex(exp_sizes["hw_data_b"]["payload_size"]),
            "expected_v13_5_map_size": exp_sizes["hw_data_b"]["map_size"],
            "expected_v13_5_map_hex": hex(exp_sizes["hw_data_b"]["map_size"]),
        },
        "globals": {
            "adt_properties": ("globals (EL2 InitDataBuilderG14V13_5 RegionC)",),
            "crs_role": "NTASI_AGX_RESOURCE_GLOBALS (index 7)",
            "stage2_attr": "Normal-Cacheable (RO in KMD) + EfiReservedMemoryType",
            "source": "adt_prepopulated" if glb_base is not None else "el2_allocated_at_boot",
            "base": glb_base,
            "base_hex": _hex(glb_base),
            "size": glb_size if glb_size is not None else exp_sizes["globals"]["map_size"],
            "size_hex": _hex(glb_size if glb_size is not None else exp_sizes["globals"]["map_size"]),
            "expected_v13_5_payload_size": exp_sizes["globals"]["payload_size"],
            "expected_v13_5_payload_hex": hex(exp_sizes["globals"]["payload_size"]),
            "expected_v13_5_map_size": exp_sizes["globals"]["map_size"],
            "expected_v13_5_map_hex": hex(exp_sizes["globals"]["map_size"]),
        },
    }

    adt_core_mask = sgx.prop_u32("gpu-core-mask")
    rtkit_vm_base = sgx.prop_u64("rtkit-private-vm-region-base")
    rtkit_vm_size = sgx.prop_u64("rtkit-private-vm-region-size")
    interrupts = sgx.prop_u32_list("interrupts")

    # G16 / T8132 optional carveout & firmware metadata (live Mac16,13 IODT)
    l2_base, l2_size = _extract_region_pair(sgx, "gfx-shared-l2-region-base", "gfx-shared-l2-region-size")
    data_base, data_size = _extract_region_pair(sgx, "gfx-data-base", "gfx-data-size")
    ro_base, ro_size = _extract_region_pair(sgx, "gfx-data-shared-ro-base", "gfx-data-shared-ro-size")
    g16_extra_regions = {
        "gfx-shared-l2-region": {"base": l2_base, "base_hex": _hex(l2_base), "size": l2_size, "size_hex": _hex(l2_size)},
        "gfx-data": {"base": data_base, "base_hex": _hex(data_base), "size": data_size, "size_hex": _hex(data_size)},
        "gfx-data-shared-ro": {"base": ro_base, "base_hex": _hex(ro_base), "size": ro_size, "size_hex": _hex(ro_size)},
    }

    return {
        "present": True,
        "compatible": sgx.prop_str_list("compatible"),
        "regs": regs,
        "interrupts": interrupts,
        "sgx_fault_irq": interrupts[0] if interrupts else None,
        "clock_gates": sgx.prop_u32_list("clock-gates"),
        "power_gates": sgx.prop_u32_list("power-gates"),
        "clock_ids": sgx.prop_u32_list("clock-ids"),
        "gpu_region_base": ttbs_base,
        "gpu_region_base_hex": _hex(ttbs_base),
        "gpu_region_size": ttbs_size,
        "gptbat_ready": sgx.prop_u32("gptbat-ready"),
        "has_kf": sgx.prop_u32("has-kf"),
        "embedded_iop_gfx_nub": sgx.get_child("iop-gfx-nub") is not None,
        "ttbat_phys_addr_base_pfn": ttbat_pfn,
        "ttbat_phys_addr_resolved_hex": _hex(ttbat_pfn_addr),
        "ttbat_pfn_matches_gpu_region_base": ttbat_pfn_consistent,
        "rtkit_private_vm_region_base": rtkit_vm_base,
        "rtkit_private_vm_region_base_hex": _hex(rtkit_vm_base),
        "rtkit_private_vm_region_size": rtkit_vm_size,
        "rtkit_private_vm_region_size_hex": _hex(rtkit_vm_size),
        "adt_gpu_core_mask": adt_core_mask,
        "adt_gpu_core_mask_hex": _hex(adt_core_mask),
        "carveouts": carveouts,
        "g16_extra_regions": g16_extra_regions,
        "iboot_uat_carveouts_complete": all(
            carveouts[k]["base"] is not None and carveouts[k]["size"] is not None
            for k in ("uat-ttbs", "uat-pagetables", "uat-handoff")
        ),
        "opp_table": _parse_perf_states(sgx),
    }


def parse_gfx_asc_node(adt: AdtNode) -> dict[str, Any]:
    """Extract /arm-io/gfx-asc (or embedded /arm-io/sgx/iop-gfx-nub on T8132) regs, IRQs, and segments."""
    node_path = "/arm-io/gfx-asc"
    embedded = False
    asc = adt.find(node_path)
    if asc is None:
        nub = adt.find("/arm-io/sgx/iop-gfx-nub")
        if nub is not None:
            asc = nub
            node_path = "/arm-io/sgx/iop-gfx-nub"
            embedded = True
    if asc is None:
        return {"present": False, "error": "/arm-io/gfx-asc (and /arm-io/sgx/iop-gfx-nub) node not found in ADT"}

    regs = [
        {"index": i, "base": base, "base_hex": hex(base), "size": size, "size_hex": hex(size)}
        for i, (base, size) in enumerate(asc.get_regs())
    ]

    interrupts = asc.prop_u32_list("interrupts")
    # Apple ADT ASCv4 interrupt order (verified against linux_t8112.dtsi & Glass verify-j414s-gsiv-allocation.py):
    #   [0] = send-not-empty, [1] = send-empty, [2] = recv-not-empty (I2A doorbell!), [3] = recv-empty (idle-asserted!)
    irq_roles: dict[str, int | None] = {
        "send_not_empty": interrupts[0] if len(interrupts) > 0 else None,
        "send_empty": interrupts[1] if len(interrupts) > 1 else None,
        "recv_not_empty": interrupts[2] if len(interrupts) > 2 else None,
        "recv_empty": interrupts[3] if len(interrupts) > 3 else None,
    }

    seg_names_raw = asc.prop_str("segment-names") or ""
    seg_names = [s for s in seg_names_raw.split(";") if s]
    seg_raw = asc.prop_bytes("segment-ranges") or b""
    segments: list[dict[str, Any]] = []
    # struct adt_segment_ranges in m1n1/src/adt.h:83: <QQQII (phys, iova, remap, size, unk)
    for idx in range(len(seg_raw) // 32):
        phys, iova, remap, size, unk = struct.unpack_from("<QQQII", seg_raw, idx * 32)
        segments.append(
            {
                "name": seg_names[idx] if idx < len(seg_names) else f"seg{idx}",
                "phys": phys,
                "phys_hex": hex(phys),
                "iova": iova,
                "iova_hex": hex(iova),
                "remap": remap,
                "remap_hex": hex(remap),
                "size": size,
                "size_hex": hex(size),
                "unk": unk,
            }
        )

    return {
        "present": True,
        "node_path": node_path,
        "embedded_under_sgx": embedded,
        "compatible": asc.prop_str_list("compatible"),
        "role": asc.prop_str("role"),
        "iop_version": asc.prop_u32("iop-version"),
        "regs": regs,
        "interrupts": interrupts,
        "interrupt_roles": irq_roles,
        "clock_gates": asc.prop_u32_list("clock-gates"),
        "power_gates": asc.prop_u32_list("power-gates"),
        "clock_ids": asc.prop_u32_list("clock-ids"),
        "segments": segments,
    }


def parse_pmgr_gfx(adt: AdtNode) -> dict[str, Any]:
    """Resolve `ps_gfx` (and child virtual GFX devices) from /arm-io/pmgr (or pmgr1 / pmgr-child)."""
    pmgr: AdtNode | None = None
    pmgr_path: str | None = None
    for candidate in ("/arm-io/pmgr", "/arm-io/pmgr1", "/arm-io/pmgr-child"):
        n = adt.find(candidate)
        if n is not None and n.prop_bytes("devices") is not None:
            pmgr = n
            pmgr_path = candidate
            break
    if pmgr is None:
        return {"present": False, "error": "No PMGR node with `devices` found (/arm-io/pmgr, pmgr1, pmgr-child)"}

    pmgr_regs = pmgr.get_regs()
    ps_regs_raw = pmgr.prop_bytes("ps-regs")
    use_group_offset = False
    if not ps_regs_raw:
        ps_regs_raw = pmgr.prop_bytes("ps-groups")
        use_group_offset = True

    ps_regs: list[tuple[int, int, int]] = []
    if ps_regs_raw:
        for off in range(0, len(ps_regs_raw) - (len(ps_regs_raw) % 12), 12):
            ps_regs.append(struct.unpack_from("<III", ps_regs_raw, off))

    devs_raw = pmgr.prop_bytes("devices") or b""
    dev_count = len(devs_raw) // PMGR_DEVICE_STRUCT_SIZE
    devices: list[dict[str, Any]] = []
    for i in range(dev_count):
        base_off = i * PMGR_DEVICE_STRUCT_SIZE
        chunk = devs_raw[base_off : base_off + PMGR_DEVICE_STRUCT_SIZE]
        flags = chunk[0]
        id1 = chunk[3]
        p_u8 = (chunk[4], chunk[5])
        p_u16 = struct.unpack_from("<HH", chunk, 4)
        addr_offset = chunk[10]  # psidx
        psreg_idx = chunk[11]
        grp_off_u32 = struct.unpack_from("<I", chunk, 16)[0]
        g_offset = grp_off_u32 & 0xFFFFFF
        g_group = (grp_off_u32 >> 24) & 0xFF
        id2 = struct.unpack_from("<H", chunk, 26)[0]
        name = chunk[32:48].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        devices.append(
            {
                "name": name,
                "flags": flags,
                "is_virtual": bool(flags & PMGR_FLAG_VIRTUAL),
                "id1": id1,
                "id2": id2,
                "parents_u8": p_u8,
                "parents_u16": p_u16,
                "psidx": addr_offset,
                "psreg": psreg_idx,
                "group": g_group,
                "offset": g_offset,
            }
        )

    u8id = (len(devices) >= 2) and (devices[0]["id1"] != devices[1]["id1"])

    def _dev_addr(dev: dict[str, Any]) -> int | None:
        if dev["is_virtual"]:
            return None
        idx = dev["group"] if use_group_offset else dev["psreg"]
        if idx >= len(ps_regs):
            return None
        reg_idx, reg_off, _mask = ps_regs[idx]
        if reg_idx >= len(pmgr_regs):
            return None
        base = pmgr_regs[reg_idx][0] + reg_off
        if use_group_offset:
            return base + dev["offset"]
        return base + (dev["psidx"] << 3)

    gfx_entries: list[dict[str, Any]] = []
    ps_gfx_entry: dict[str, Any] | None = None
    for d in devices:
        uname = d["name"].upper()
        if uname in ("GFX", "GFX-SGX", "GFX-BUSY", "GFX-ASC", "GPX", "AFR") or uname.startswith("GFX"):
            addr = _dev_addr(d)
            entry = {
                "name": d["name"],
                "id": d["id1"] if u8id else d["id2"],
                "is_virtual": d["is_virtual"],
                "parents": list(d["parents_u8"] if u8id else d["parents_u16"]),
                "psreg_idx": d["group"] if use_group_offset else d["psreg"],
                "psidx": d["psidx"],
                "mmio_addr": addr,
                "mmio_addr_hex": _hex(addr),
            }
            gfx_entries.append(entry)
            if uname == "GFX" and not d["is_virtual"]:
                ps_gfx_entry = entry

    return {
        "present": True,
        "node_path": pmgr_path,
        "compatible": pmgr.prop_str_list("compatible"),
        "pmgr_reg0_hex": _hex(pmgr_regs[0][0]) if pmgr_regs else None,
        "device_count": dev_count,
        "uses_u8_id": u8id,
        "uses_group_offset": use_group_offset,
        "ps_gfx": ps_gfx_entry,
        "gfx_devices": gfx_entries,
    }


# ---------------------------------------------------------------------------
# Read-only PMGR clock & conditional safe SGX register probing
# ---------------------------------------------------------------------------

def decode_pmgr_pstate(reg_val: int) -> dict[str, Any]:
    """Decode a 32-bit Apple PMGR PS register snapshot (read-only)."""
    actual = (reg_val >> 4) & 0xF
    desired = reg_val & 0xF
    was_pwrgated = bool((reg_val >> 8) & 1)
    was_clkgated = bool((reg_val >> 9) & 1)
    dev_disable = bool((reg_val >> 10) & 1)
    busy = bool((reg_val >> 11) & 1)
    auto_enable = bool((reg_val >> 28) & 1)
    reset = bool((reg_val >> 31) & 1)

    state_names = {
        PMGR_PS_PWRGATE: "PWRGATE",
        PMGR_PS_CLKGATE: "CLKGATE",
        PMGR_PS_ACTIVE: "ACTIVE",
    }
    is_clocked_safe = (actual == PMGR_PS_ACTIVE) and (not reset) and (not dev_disable)
    return {
        "raw": reg_val,
        "raw_hex": f"0x{reg_val:08x}",
        "actual": actual,
        "actual_name": state_names.get(actual, f"STATE_{actual:#x}"),
        "desired": desired,
        "desired_name": state_names.get(desired, f"STATE_{desired:#x}"),
        "was_pwrgated": was_pwrgated,
        "was_clkgated": was_clkgated,
        "dev_disable": dev_disable,
        "busy": busy,
        "auto_enable": auto_enable,
        "reset": reset,
        "clock_enabled_safe_to_read_sgx": is_clocked_safe,
    }


def decode_sgx_core_mask(
    core_mask_0: int,
    chip_id: int | None = None,
    id_counts_1: int | None = None,
) -> dict[str, Any]:
    """Decode GPU active core mask and classify M2 (T8112) & M4 (T8132/T6040/T6041) SKUs."""
    max_cores_per_cluster = 10 if chip_id in (0x8112, 0x8132, 0x6040, 0x6041) else 8
    clusters = 1
    if isinstance(id_counts_1, int) and id_counts_1 != 0:
        c_cores = id_counts_1 & 0xFF
        c_clusters = (id_counts_1 >> 8) & 0xFF
        if 1 <= c_cores <= 16:
            max_cores_per_cluster = c_cores
        if 1 <= c_clusters <= 8:
            clusters = c_clusters

    cluster_mask = (1 << max_cores_per_cluster) - 1
    active_mask = core_mask_0 & cluster_mask
    active_cores = bin(active_mask).count("1")

    sku = None
    if chip_id == 0x8112:
        if active_cores == 8:
            sku = "Mac14,2 M2 8-core GPU (G14G binned)"
        elif active_cores == 10:
            sku = "Mac14,2 M2 10-core GPU (G14G full)"
        else:
            sku = f"T8112 G14G ({active_cores}-core active)"
    elif chip_id == 0x8132:
        if active_cores == 10:
            sku = "Mac16,13 M4 10-core GPU (G16G full)"
        elif active_cores == 8:
            sku = "Mac16,13 M4 8-core GPU (G16G binned)"
        else:
            sku = f"T8132 G16G ({active_cores}-core active)"
    elif chip_id == 0x6040:
        sku = f"T6040 M4 Pro GPU (G16S, {active_cores}-core/cluster, {clusters} cluster(s))"
    elif chip_id == 0x6041:
        sku = f"Mac16,5 M4 Max GPU (G16X, {active_cores}-core/cluster, {clusters} cluster(s))"

    return {
        "raw_core_mask_0": core_mask_0,
        "raw_core_mask_0_hex": hex(core_mask_0),
        "active_mask": active_mask,
        "active_mask_hex": hex(active_mask),
        "active_cores": active_cores,
        "max_cores_per_cluster": max_cores_per_cluster,
        "clusters": clusters,
        "sku_classification": sku,
    }


def decode_sgx_id_version(id_version: int) -> dict[str, Any]:
    hw_gen = (id_version >> 24) & 0xFF
    hw_variant = (id_version >> 16) & 0xFF
    revision = (id_version >> 8) & 0xFF
    rev_major = (revision >> 4) & 0xF
    rev_minor = revision & 0xF
    rev_str = f"{chr(ord('A') + rev_major)}{rev_minor}" if rev_major < 26 else f"0x{revision:02x}"
    return {
        "raw": id_version,
        "raw_hex": f"0x{id_version:08x}",
        "hw_generation": hw_gen,
        "hw_variant": hw_variant,
        "revision_raw": revision,
        "revision_str": rev_str,
    }


def probe_pmgr_and_sgx_mmio(
    read32_fn: Callable[[int], int] | None,
    pmgr_gfx: dict[str, Any],
    sgx_info: dict[str, Any],
    chip_id: int | None,
) -> dict[str, Any]:
    """Strictly read-only probe of `ps_gfx` and (ONLY if clocked) safe SGX ID/fuse registers."""
    if read32_fn is None:
        return {
            "live_mmio_performed": False,
            "ps_gfx_status": None,
            "sgx_mmio_read": False,
            "sgx_mmio_skipped_reason": "offline_mode_no_live_proxy",
            "sgx_registers": {},
            "core_mask_summary": (
                decode_sgx_core_mask(sgx_info["adt_gpu_core_mask"], chip_id=chip_id)
                if sgx_info.get("adt_gpu_core_mask") is not None
                else None
            ),
            "id_version_decoded": None,
        }

    ps_gfx_meta = pmgr_gfx.get("ps_gfx") if pmgr_gfx else None
    ps_gfx_addr = ps_gfx_meta.get("mmio_addr") if isinstance(ps_gfx_meta, dict) else None
    if not isinstance(ps_gfx_addr, int):
        return {
            "live_mmio_performed": False,
            "ps_gfx_status": None,
            "sgx_mmio_read": False,
            "sgx_mmio_skipped_reason": "ps_gfx_mmio_address_unresolved",
            "sgx_registers": {},
            "core_mask_summary": None,
            "id_version_decoded": None,
        }

    ps_raw = int(read32_fn(ps_gfx_addr)) & 0xFFFFFFFF
    ps_decoded = decode_pmgr_pstate(ps_raw)

    # CRITICAL SAFETY INVARIANT: NEVER touch SGX MMIO if ps_gfx is not ACTIVE!
    if not ps_decoded["clock_enabled_safe_to_read_sgx"]:
        return {
            "live_mmio_performed": True,
            "ps_gfx_addr_hex": hex(ps_gfx_addr),
            "ps_gfx_status": ps_decoded,
            "sgx_mmio_read": False,
            "sgx_mmio_skipped_reason": (
                f"ps_gfx_not_active (actual={ps_decoded['actual_name']}, "
                f"reset={ps_decoded['reset']}, dev_disable={ps_decoded['dev_disable']}); "
                "refusing SGX MMIO reads to prevent bus fault on unclocked block"
            ),
            "sgx_registers": {},
            "core_mask_summary": (
                decode_sgx_core_mask(sgx_info["adt_gpu_core_mask"], chip_id=chip_id)
                if sgx_info.get("adt_gpu_core_mask") is not None
                else None
            ),
            "id_version_decoded": None,
        }

    sgx_regs_list = sgx_info.get("regs") or []
    if not sgx_regs_list:
        return {
            "live_mmio_performed": True,
            "ps_gfx_addr_hex": hex(ps_gfx_addr),
            "ps_gfx_status": ps_decoded,
            "sgx_mmio_read": False,
            "sgx_mmio_skipped_reason": "sgx_reg0_missing",
            "sgx_registers": {},
            "core_mask_summary": None,
            "id_version_decoded": None,
        }

    sgx_base = int(sgx_regs_list[0]["base"])
    sgx_size = int(sgx_regs_list[0]["size"])
    reg_table = SGX_SAFE_REGS_G14X if chip_id in (0x6020, 0x6021, 0x6022) else SGX_SAFE_REGS_G14G

    observed: dict[str, dict[str, Any]] = {}
    for name, off in reg_table.items():
        if off + 4 > sgx_size:
            continue
        addr = sgx_base + off
        val = int(read32_fn(addr)) & 0xFFFFFFFF
        observed[name] = {"offset_hex": hex(off), "addr_hex": hex(addr), "value": val, "value_hex": f"0x{val:08x}"}

    core_mask_summary = None
    if "CORE_MASK_0" in observed:
        id_counts_1 = observed["ID_10_COUNTS_1"]["value"] if "ID_10_COUNTS_1" in observed else None
        core_mask_summary = decode_sgx_core_mask(
            observed["CORE_MASK_0"]["value"], chip_id=chip_id, id_counts_1=id_counts_1
        )
    id_ver_decoded = (
        decode_sgx_id_version(observed["ID_00_VERSION"]["value"])
        if "ID_00_VERSION" in observed
        else None
    )

    return {
        "live_mmio_performed": True,
        "ps_gfx_addr_hex": hex(ps_gfx_addr),
        "ps_gfx_status": ps_decoded,
        "sgx_mmio_read": True,
        "sgx_mmio_skipped_reason": None,
        "sgx_registers": observed,
        "core_mask_summary": core_mask_summary,
        "id_version_decoded": id_ver_decoded,
    }


def probe_from_adt(
    adt: AdtNode,
    *,
    read32_fn: Callable[[int], int] | None = None,
    boot_args: dict[str, Any] | None = None,
    mode: str = "adt-dump",
    source: str | None = None,
) -> dict[str, Any]:
    """Run the full read-only Gate-0 AGX analysis against a parsed AdtNode."""
    platform = parse_platform_info(adt, boot_args=boot_args)
    chip_id = platform.get("chip_id")
    sgx = parse_sgx_node(adt, chip_id=chip_id)
    gfx_asc = parse_gfx_asc_node(adt)
    pmgr_gfx = parse_pmgr_gfx(adt)
    mmio_probe = probe_pmgr_and_sgx_mmio(read32_fn, pmgr_gfx, sgx, chip_id)

    fw_status = platform["firmware_abi"]["status"]
    carveouts_ok = bool(sgx.get("iboot_uat_carveouts_complete"))
    gate0_ready = (fw_status == "GREEN") and carveouts_ok and bool(sgx.get("present")) and bool(gfx_asc.get("present"))

    return {
        "schema_version": 1,
        "probe_name": "m2_agx_gate0_probe",
        "read_only_verified": True,
        "timestamp_utc": dt.datetime.now(dt.timezone.utc).isoformat().replace("+00:00", "Z"),
        "mode": mode,
        "source": source,
        "gate0_verdict": {
            "firmware_verdict": platform["firmware_abi"]["verdict"],
            "firmware_status": fw_status,
            "iboot_uat_carveouts_complete": carveouts_ok,
            "ready_for_phase2_activation": gate0_ready,
            "summary": platform["firmware_abi"]["reason"],
        },
        "platform": platform,
        "sgx": sgx,
        "gfx_asc": gfx_asc,
        "pmgr": pmgr_gfx,
        "mmio_probe": mmio_probe,
    }


# ---------------------------------------------------------------------------
# Synthetic Mock Builder (host-testable offline without M2 attached)
# ---------------------------------------------------------------------------

def _cstr(s: str, pad_to: int = 0) -> bytes:
    b = s.encode("ascii") + b"\x00"
    if pad_to and len(b) < pad_to:
        b = b.ljust(pad_to, b"\x00")
    return b


def build_mock_t8112_adt(
    *,
    firmware_version: str = "iBoot-8422.141.2",
    system_firmware_version: str = "mBoot-20457.1.29",
    core_mask_prop: int | None = None,
) -> AdtNode:
    """Build a realistic synthetic Mac14,2 (T8112 / G14G) ADT mirroring live J413 hardware."""
    # /chosen
    chosen_props: dict[str, bytes] = {
        "name": _cstr("chosen"),
        "chip-id": struct.pack("<I", 0x8112),
        "board-id": struct.pack("<I", 0x28),
        "dram-base": struct.pack("<Q", 0x800000000),
        "dram-size": struct.pack("<Q", 16 * 1024**3),
        "dram-type": _cstr("LPDDR5"),
        "firmware-version": _cstr(firmware_version, pad_to=256),
        "system-firmware-version": _cstr(system_firmware_version),
    }
    cmap = AdtNode(
        name="carveout-memory-map",
        properties={
            "name": _cstr("carveout-memory-map"),
            "region-id-8": struct.pack("<QQ", 0xBFFFB8000, 0x4000),
            "region-id-52": struct.pack("<QQ", 0xBFFF78000, 0x40000),
            "region-id-56": struct.pack("<QQ", 0xBFFF70000, 0x4000),
        },
    )
    chosen = AdtNode(name="chosen", properties=chosen_props, children=[cmap])
    cmap.parent = chosen

    # /product
    product = AdtNode(
        name="product",
        properties={
            "name": _cstr("product"),
            "product-name": _cstr("MacBook Air (M2, 2022)"),
            "product-soc-name": _cstr("Apple M2"),
            "graphics-featureset-class": _cstr("APPLE8"),
        },
    )

    # /arm-io/sgx
    perf_states = [
        (0, 125),
        (444_000_000, 610),
        (612_000_000, 655),
        (808_000_000, 690),
        (968_000_000, 755),
        (1_110_000_000, 785),
        (1_236_000_000, 855),
        (1_338_000_000, 910),
        (1_398_000_000, 945),
    ]
    perf_sram = [(f, max(780, v)) for f, v in perf_states]
    sgx_props: dict[str, bytes] = {
        "name": _cstr("sgx"),
        "compatible": _cstr("gpu,t8112"),
        "reg": struct.pack("<QQQQ", 0x04000000, 0x04000000, 0x04D00000, 0x00020000),
        "interrupts": struct.pack("<5I", 697, 698, 699, 700, 713),
        "clock-gates": struct.pack("<2I", 357, 358),
        "power-gates": struct.pack("<2I", 357, 358),
        "clock-ids": struct.pack("<I", 358),
        "gpu-num-perf-states": struct.pack("<I", 8),
        "perf-state-count": struct.pack("<I", len(perf_states)),
        "perf-state-table-count": struct.pack("<I", 1),
        "perf-states": b"".join(struct.pack("<II", f, v) for f, v in perf_states),
        "perf-states-sram": b"".join(struct.pack("<II", f, v) for f, v in perf_sram),
        "gpu-region-base": struct.pack("<Q", 0xBFFFB8000),
        "gpu-region-size": struct.pack("<Q", 0x4000),
        "gptbat-ready": struct.pack("<I", 1),
        "ttbat-phys-addr-base": struct.pack("<I", 0xBFFFB8000 >> 14),
        "gfx-shared-region-base": struct.pack("<Q", 0xBFFF78000),
        "gfx-shared-region-size": struct.pack("<Q", 0x40000),
        "gfx-handoff-base": struct.pack("<Q", 0xBFFF70000),
        "gfx-handoff-size": struct.pack("<Q", 0x4000),
        "rtkit-private-vm-region-base": struct.pack("<Q", 0xFFFFFF8000000000),
        "rtkit-private-vm-region-size": struct.pack("<Q", 0x2000000000),
    }
    if core_mask_prop is not None:
        sgx_props["gpu-core-mask"] = struct.pack("<I", core_mask_prop)
    sgx = AdtNode(name="sgx", properties=sgx_props)

    # /arm-io/gfx-asc
    seg_ranges = (
        struct.pack("<QQQII", 0x8009B0000, 0xFFFFFF8000000000, 0x8009B0000, 0x54000, 1)
        + struct.pack("<QQQII", 0x801A1C000, 0xFFFFFF8000054000, 0x801A1C000, 0x78000, 0)
    )
    gfx_asc = AdtNode(
        name="gfx-asc",
        properties={
            "name": _cstr("gfx-asc"),
            "compatible": _cstr("iop,ascwrap-v4"),
            "role": _cstr("GFX"),
            "iop-version": struct.pack("<I", 1),
            "reg": struct.pack("<QQQQ", 0x06400000, 0x6C000, 0x06050000, 0x8),
            "interrupts": struct.pack("<4I", 710, 709, 712, 711),
            "clock-gates": struct.pack("<I", 359),
            "power-gates": struct.pack("<I", 359),
            "clock-ids": struct.pack("<I", 358),
            "segment-names": _cstr("__TEXT;__DATA"),
            "segment-ranges": seg_ranges,
        },
    )

    # /arm-io/pmgr with real T8112 ps_gfx entry (reg[0]=0x23b700000, ps-regs[9]=offset 0x400, psidx=6 -> 0x23b700430)
    def _pmgr_dev(
        name: str,
        *,
        flags: int,
        id2: int,
        psreg: int = 0,
        psidx: int = 0,
        parent0: int = 0,
    ) -> bytes:
        buf = bytearray(PMGR_DEVICE_STRUCT_SIZE)
        buf[0] = flags
        struct.pack_into("<HH", buf, 4, parent0, 0)
        buf[10] = psidx
        buf[11] = psreg
        struct.pack_into("<H", buf, 26, id2)
        nb = name.encode("ascii")[:16]
        buf[32 : 32 + len(nb)] = nb
        return bytes(buf)

    ps_regs_list = [(0, 0, 0)] * 10
    ps_regs_list[9] = (0, 0x400, 0x7FFFFF)
    pmgr = AdtNode(
        name="pmgr",
        properties={
            "name": _cstr("pmgr"),
            "compatible": _cstr("pmgr1,t8112"),
            "reg": struct.pack("<QQQQ", 0x3B700000, 0xCC000, 0x3D280000, 0x7C000),
            "ps-regs": b"".join(struct.pack("<III", r, o, m) for r, o, m in ps_regs_list),
            "devices": b"".join(
                [
                    _pmgr_dev("DUMMY0", flags=0x00, id2=1),
                    _pmgr_dev("DUMMY1", flags=0x00, id2=2),
                    _pmgr_dev("GFX", flags=0xA2, id2=121, psreg=9, psidx=6),
                    _pmgr_dev("GFX-SGX", flags=PMGR_FLAG_VIRTUAL, id2=357, parent0=121),
                    _pmgr_dev("GFX-ASC", flags=PMGR_FLAG_VIRTUAL, id2=359, parent0=121),
                ]
            ),
        },
    )

    arm_io = AdtNode(
        name="arm-io",
        properties={
            "name": _cstr("arm-io"),
            "#address-cells": struct.pack("<I", 2),
            "#size-cells": struct.pack("<I", 2),
            "ranges": struct.pack("<QQQ", 0x0, 0x200000000, 0x100000000),
        },
        children=[sgx, gfx_asc, pmgr],
    )
    for c in arm_io.children:
        c.parent = arm_io

    root = AdtNode(
        name="device-tree",
        properties={
            "name": _cstr("device-tree"),
            "#address-cells": struct.pack("<I", 2),
            "#size-cells": struct.pack("<I", 2),
            "model": _cstr("Mac14,2"),
            "target-type": _cstr("J413"),
            "target-sub-type": _cstr("J413AP"),
            "platform-name": _cstr("t8112"),
            "regulatory-model-number": _cstr("A2681"),
            "serial-number": _cstr("MOCKMAC142"),
            "compatible": b"J413AP\x00Mac14,2\x00AppleARM\x00",
        },
        children=[chosen, product, arm_io],
    )
    for c in root.children:
        c.parent = root
    return root


def build_mock_t8132_adt(
    *,
    firmware_version: str = "iBoot-11881.140.96",
    system_firmware_version: str = "iBoot-11881.140.96",
    core_mask_prop: int | None = None,
) -> AdtNode:
    """Build a realistic synthetic Mac16,13 (J715AP / T8132 / G16G) ADT matching live hardware."""
    chosen_props: dict[str, bytes] = {
        "name": _cstr("chosen"),
        "chip-id": struct.pack("<I", 0x8132),
        "board-id": struct.pack("<I", 0x2E),
        "dram-base": struct.pack("<Q", 0x10000000000),
        "dram-size": struct.pack("<Q", 16 * 1024**3),
        "dram-type": _cstr("LPDDR5X"),
        "firmware-version": _cstr(firmware_version, pad_to=256),
        "system-firmware-version": _cstr(system_firmware_version),
    }
    cmap = AdtNode(
        name="carveout-memory-map",
        properties={
            "name": _cstr("carveout-memory-map"),
            "region-id-8": struct.pack("<QQ", 0x103FFFB8000, 0x4000),
            "region-id-52": struct.pack("<QQ", 0x103FFF78000, 0x40000),
            "region-id-56": struct.pack("<QQ", 0x103FFF70000, 0x4000),
        },
    )
    chosen = AdtNode(name="chosen", properties=chosen_props, children=[cmap])
    cmap.parent = chosen

    product = AdtNode(
        name="product",
        properties={
            "name": _cstr("product"),
            "product-name": _cstr("MacBook Air (15-inch, M4, 2025)"),
            "product-soc-name": _cstr("Apple M4"),
            "graphics-featureset-class": _cstr("APPLE9"),
        },
    )

    perf_states = [
        (0, 125),
        (338_000_000, 550),
        (426_000_000, 565),
        (516_000_000, 582),
        (606_000_000, 602),
        (702_000_000, 624),
        (798_000_000, 648),
        (888_000_000, 672),
        (966_000_000, 696),
        (1_038_000_000, 722),
        (1_110_000_000, 748),
        (1_182_000_000, 776),
        (1_254_000_000, 806),
        (1_326_000_000, 836),
        (1_398_000_000, 868),
        (1_470_000_000, 902),
    ]
    perf_sram = [(f, max(720, v)) for f, v in perf_states]
    iop_gfx_nub = AdtNode(
        name="iop-gfx-nub",
        properties={
            "name": _cstr("iop-gfx-nub"),
            "compatible": _cstr("iop-nub,rtkit-oslog"),
            "role": _cstr("GFX"),
            "iop-version": struct.pack("<I", 2),
        },
    )
    # arm-io translates bus 0x0 -> CPU 0x200000000 (size 0x3A0000000):
    #   sgx reg[0] = 0x100000000 -> CPU 0x300000000 (sz 0x4000000)
    #   sgx reg[1] = 0x100D00000 -> CPU 0x300D00000 (sz 0x180000)
    sgx_props: dict[str, bytes] = {
        "name": _cstr("sgx"),
        "compatible": _cstr("gpu,t8132"),
        "reg": struct.pack("<QQQQ", 0x100000000, 0x04000000, 0x100D00000, 0x00180000),
        "interrupts": struct.pack("<8I", 975, 976, 977, 978, 997, 999, 990, 992),
        "has-kf": struct.pack("<I", 1),
        "gpu-num-perf-states": struct.pack("<I", 15),
        "perf-state-count": struct.pack("<I", len(perf_states)),
        "perf-state-table-count": struct.pack("<I", 1),
        "perf-states": b"".join(struct.pack("<II", f, v) for f, v in perf_states),
        "perf-states-sram": b"".join(struct.pack("<II", f, v) for f, v in perf_sram),
        "gpu-region-base": struct.pack("<Q", 0x103FFFB8000),
        "gpu-region-size": struct.pack("<Q", 0x4000),
        "gptbat-ready": struct.pack("<I", 1),
        "ttbat-phys-addr-base": struct.pack("<I", 0x103FFFB8000 >> 14),
        "gfx-shared-region-base": struct.pack("<Q", 0x103FFF78000),
        "gfx-shared-region-size": struct.pack("<Q", 0x40000),
        "gfx-handoff-base": struct.pack("<Q", 0x103FFF70000),
        "gfx-handoff-size": struct.pack("<Q", 0x4000),
        "gfx-shared-l2-region-base": struct.pack("<Q", 0x103FFF74000),
        "gfx-shared-l2-region-size": struct.pack("<Q", 0x4000),
        "gfx-data-base": struct.pack("<Q", 0x10001E88000),
        "gfx-data-size": struct.pack("<Q", 0xD0000),
        "gfx-data-shared-ro-base": struct.pack("<Q", 0x10001F58000),
        "gfx-data-shared-ro-size": struct.pack("<Q", 0x8000),
        "rtkit-private-vm-region-base": struct.pack("<Q", 0xFFFFFC0000000000),
        "rtkit-private-vm-region-size": struct.pack("<Q", 0x2000000000),
    }
    if core_mask_prop is not None:
        sgx_props["gpu-core-mask"] = struct.pack("<I", core_mask_prop)
    sgx = AdtNode(name="sgx", properties=sgx_props, children=[iop_gfx_nub])
    iop_gfx_nub.parent = sgx

    def _pmgr_dev(
        name: str,
        *,
        flags: int,
        id2: int,
        psreg: int = 0,
        psidx: int = 0,
        parent0: int = 0,
    ) -> bytes:
        buf = bytearray(PMGR_DEVICE_STRUCT_SIZE)
        buf[0] = flags
        struct.pack_into("<HH", buf, 4, parent0, 0)
        buf[10] = psidx
        buf[11] = psreg
        struct.pack_into("<H", buf, 26, id2)
        nb = name.encode("ascii")[:16]
        buf[32 : 32 + len(nb)] = nb
        return bytes(buf)

    ps_regs_list = [(0, 0, 0)] * 10
    ps_regs_list[9] = (0, 0x400, 0x7FFFFF)
    # pmgr reg[0] = 0x180700000 -> CPU 0x380700000 (sz 0xCC000), ps_gfx -> 0x380700430
    pmgr = AdtNode(
        name="pmgr",
        properties={
            "name": _cstr("pmgr"),
            "compatible": _cstr("pmgr1,t8132"),
            "reg": struct.pack("<QQQQ", 0x180700000, 0xCC000, 0x188280000, 0x80000),
            "ps-regs": b"".join(struct.pack("<III", r, o, m) for r, o, m in ps_regs_list),
            "devices": b"".join(
                [
                    _pmgr_dev("DUMMY0", flags=0x00, id2=1),
                    _pmgr_dev("DUMMY1", flags=0x00, id2=2),
                    _pmgr_dev("GFX", flags=0xA2, id2=121, psreg=9, psidx=6),
                    _pmgr_dev("GFX-SGX", flags=PMGR_FLAG_VIRTUAL, id2=357, parent0=121),
                ]
            ),
        },
    )

    arm_io = AdtNode(
        name="arm-io",
        properties={
            "name": _cstr("arm-io"),
            "#address-cells": struct.pack("<I", 2),
            "#size-cells": struct.pack("<I", 2),
            "ranges": struct.pack("<QQQ", 0x0, 0x200000000, 0x3A0000000),
        },
        children=[sgx, pmgr],
    )
    for c in arm_io.children:
        c.parent = arm_io

    root = AdtNode(
        name="device-tree",
        properties={
            "name": _cstr("device-tree"),
            "#address-cells": struct.pack("<I", 2),
            "#size-cells": struct.pack("<I", 2),
            "model": _cstr("Mac16,13"),
            "target-type": _cstr("J715"),
            "target-sub-type": _cstr("J715AP"),
            "platform-name": _cstr("t8132"),
            "regulatory-model-number": _cstr("A3241"),
            "serial-number": _cstr("MOCKMAC1613"),
            "compatible": b"J715AP\x00Mac16,13\x00AppleARM\x00",
        },
        children=[chosen, product, arm_io],
    )
    for c in root.children:
        c.parent = root
    return root


def build_mock_mmio_reader(
    *,
    ps_gfx_val: int = 0x000000FF,  # ACTUAL=0xF (ACTIVE), DESIRED=0xF
    core_mask_0: int = 0x000000FF,  # 8-core Mac14,2 (use 0x3FF for 10-core)
    id_version: int = 0x06021100,   # Gen=6 (G14), Variant=2 (G), Rev=B1
    id_counts_1: int = 0x0001010A,  # 1 die, 1 cluster, 10 max cores/cluster
    id_counts_2: int = 0x00010000,
    ps_gfx_addr: int = 0x23B700430,
    sgx_base: int = 0x204000000,
    sgx_size: int = 0x04000000,
) -> Callable[[int], int]:
    """Return a mock read32 function that raises AssertionError on unclocked SGX access."""
    mem: dict[int, int] = {
        ps_gfx_addr: ps_gfx_val,
        sgx_base + 0xD01500: core_mask_0,
        sgx_base + 0xD04000: id_version,
        sgx_base + 0xD04004: 0x00000000,
        sgx_base + 0xD04008: 0x00000000,
        sgx_base + 0xD0400C: 0x00000000,
        sgx_base + 0xD04010: id_counts_1,
        sgx_base + 0xD04014: id_counts_2,
        sgx_base + 0xD04018: 0x00000000,
        sgx_base + 0xD0401C: 0x00000000,
        sgx_base + 0xD08024: 0x00000000,
    }
    clocked = ((ps_gfx_val >> 4) & 0xF) == PMGR_PS_ACTIVE and not (ps_gfx_val & (1 << 31))

    def _read32(addr: int) -> int:
        if sgx_base <= addr < (sgx_base + sgx_size) and not clocked:
            raise AssertionError(
                f"SAFETY VIOLATION: Attempted SGX MMIO read at {addr:#x} while ps_gfx={ps_gfx_val:#x} is NOT clocked!"
            )
        return mem.get(addr, 0)

    return _read32


# ---------------------------------------------------------------------------
# Live m1n1 proxy connection (strictly read-only, ZERO m1n1.setup / m1n1.hw.pmu)
# ---------------------------------------------------------------------------

def _run_live_probe(dev: str, save_adt: Path | None = None) -> dict[str, Any]:
    safe_dev = assert_safe_tty(dev)
    if str(M1N1_PROXY) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXY))

    # ONLY safe read-only proxyclient modules; NEVER m1n1.setup or m1n1.hw.pmu!
    from m1n1.proxy import M1N1Proxy, UartInterface
    from m1n1.proxyutils import ProxyUtils

    _assert_no_m1n1_setup()

    iface = UartInterface(device=safe_dev, debug=False)
    p = M1N1Proxy(iface, debug=False)
    u = ProxyUtils(p, heap_size=16 * 1024 * 1024)

    ba = u.ba
    adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
    adt_bytes = iface.readmem(adt_phys, ba.devtree_size)
    if save_adt is not None:
        _assert_safe_output_path(save_adt)
        save_adt.parent.mkdir(parents=True, exist_ok=True)
        save_adt.write_bytes(adt_bytes)

    adt = parse_adt_binary(adt_bytes)
    boot_args_info: dict[str, Any] = {
        "phys_base_hex": hex(ba.phys_base),
        "mem_size": ba.mem_size,
        "mem_size_gib": round(ba.mem_size / (1024**3), 2),
        "adt_phys_hex": hex(adt_phys),
        "adt_size": len(adt_bytes),
        "fb_base_hex": hex(ba.video.base),
        "fb_width": ba.video.width,
        "fb_height": ba.video.height,
        "fb_stride": ba.video.stride,
        "fb_depth": ba.video.depth,
    }
    _assert_no_m1n1_setup()
    return probe_from_adt(
        adt,
        read32_fn=p.read32,
        boot_args=boot_args_info,
        mode="live",
        source=safe_dev,
    )


# ---------------------------------------------------------------------------
# Human-readable summary formatting
# ---------------------------------------------------------------------------

def format_human_summary(report: dict[str, Any]) -> str:
    plat = report["platform"]
    fw = plat["firmware_abi"]
    sgx = report["sgx"]
    asc = report["gfx_asc"]
    pmgr = report["pmgr"]
    mmio = report["mmio_probe"]
    gv = report["gate0_verdict"]

    lines: list[str] = [
        "========================================================================",
        " M2 AGX (G14G) Gate-0 Read-Only Hardware & Firmware Probe",
        "========================================================================",
        f"Mode            : {report['mode']} ({report['source']})",
        f"Platform        : {plat.get('model')} ({plat.get('target_type')}/{plat.get('target_sub_type')}) "
        f"| SoC: {plat.get('product_soc_name') or plat.get('platform_name')} "
        f"| Chip: {plat.get('chip_id_hex')} | Board: {plat.get('board_id_hex')}",
        f"DRAM            : {plat.get('dram_size_gib')} GiB {plat.get('dram_type')} @ {plat.get('dram_base_hex')}",
        "",
        "[1] Gate-0 Firmware ABI Verdict",
        f"  Verdict       : {fw['verdict']}",
        f"  OS Firmware   : {fw.get('raw_version')} (macOS {fw.get('macos_version')}, tag={fw.get('abi_tag')}, via {fw.get('source')})",
        f"  System FW     : {fw.get('system_firmware_version')} (SFR macOS {fw.get('system_firmware_macos')})",
        f"  InitData      : {fw.get('initdata_builder')}",
        f"  Assessment    : {fw.get('reason')}",
        "",
        "[2] GPU Carveouts (6 Regions) & /arm-io/sgx Metadata",
        f"  Compatible    : {', '.join(sgx.get('compatible') or [])}",
    ]
    for reg in sgx.get("regs") or []:
        lines.append(f"  SGX reg[{reg['index']}]    : {reg['base_hex']} (+{reg['size_hex']})")
    lines.append(
        f"  SGX IRQs      : {sgx.get('interrupts')} (primary fault IRQ={sgx.get('sgx_fault_irq')})"
    )
    lines.append(
        f"  RTKit Priv VM : {sgx.get('rtkit_private_vm_region_base_hex')} (+{sgx.get('rtkit_private_vm_region_size_hex')})"
    )
    lines.append(
        f"  TTBAT PFN chk : pfn={sgx.get('ttbat_phys_addr_base_pfn')} -> "
        f"{sgx.get('ttbat_phys_addr_resolved_hex')} (matches gpu-region-base={sgx.get('ttbat_pfn_matches_gpu_region_base')})"
    )
    lines.append("  6 DRAM Carveouts:")
    for cname, cinfo in (sgx.get("carveouts") or {}).items():
        base_s = cinfo.get("base_hex") or "<EL2 top-of-RAM alloc>"
        size_s = cinfo.get("size_hex") or "?"
        extra = ""
        if "expected_v13_5_payload_hex" in cinfo:
            extra = f" (G14G V13.5 payload={cinfo['expected_v13_5_payload_hex']}, map={cinfo['expected_v13_5_map_hex']})"
        elif cinfo.get("carveout_map_ref"):
            extra = f" [{cinfo['carveout_map_ref']}]"
        lines.append(f"    - {cname:15s}: {base_s:>12s}  size={size_s:<8s} [{cinfo['source']}]{extra}")

    opp = sgx.get("opp_table") or {}
    lines.append(
        f"  OPP Table     : {opp.get('perf_state_count')} states "
        f"({opp.get('min_active_freq_mhz')} .. {opp.get('max_freq_mhz')} MHz)"
    )
    for st in opp.get("states") or []:
        lines.append(
            f"    P{st['index']}: {st['freq_mhz']:7.1f} MHz  core={st['volt_mv']} mV  sram={st['sram_volt_mv']} mV"
        )

    lines.extend(["", "[3] /arm-io/gfx-asc Coprocessor & Mailbox IRQs"])
    if asc.get("present"):
        lines.append(f"  Compatible    : {', '.join(asc.get('compatible') or [])} (role={asc.get('role')})")
        for reg in asc.get("regs") or []:
            lines.append(f"  ASC reg[{reg['index']}]    : {reg['base_hex']} (+{reg['size_hex']})")
        ir = asc.get("interrupt_roles") or {}
        lines.append(
            f"  ASC IRQs      : raw={asc.get('interrupts')} "
            f"[send_ne={ir.get('send_not_empty')}, send_e={ir.get('send_empty')}, "
            f"recv_ne(doorbell)={ir.get('recv_not_empty')}, recv_e(idle-high!)={ir.get('recv_empty')}]"
        )
        for seg in asc.get("segments") or []:
            lines.append(
                f"  FW Segment    : {seg['name']:6s} phys={seg['phys_hex']} iova={seg['iova_hex']} size={seg['size_hex']}"
            )
    else:
        lines.append(f"  ERROR         : {asc.get('error')}")

    lines.extend(["", "[4] PMGR ps_gfx Clock Status & Safe SGX Fuse/ID Probe (Read-Only)"])
    ps_meta = pmgr.get("ps_gfx") if isinstance(pmgr, dict) else None
    if isinstance(ps_meta, dict):
        lines.append(
            f"  PMGR ps_gfx   : {ps_meta.get('mmio_addr_hex')} "
            f"(id={ps_meta.get('id')}, psreg={ps_meta.get('psreg_idx')}, psidx={ps_meta.get('psidx')})"
        )
    else:
        lines.append("  PMGR ps_gfx   : unresolved")

    ps_st = mmio.get("ps_gfx_status")
    if isinstance(ps_st, dict):
        lines.append(
            f"  ps_gfx reg    : {ps_st['raw_hex']} "
            f"(actual={ps_st['actual_name']}, desired={ps_st['desired_name']}, "
            f"auto={ps_st['auto_enable']}, reset={ps_st['reset']}, safe_to_read_sgx={ps_st['clock_enabled_safe_to_read_sgx']})"
        )
    if mmio.get("sgx_mmio_read"):
        cm = mmio.get("core_mask_summary")
        iv = mmio.get("id_version_decoded")
        if iv:
            lines.append(
                f"  SGX ID_VERSION: {iv['raw_hex']} (gen={iv['hw_generation']}, var={iv['hw_variant']}, rev={iv['revision_str']})"
            )
        if cm:
            lines.append(
                f"  GPU Core Mask : {cm['active_mask_hex']} -> {cm['active_cores']} active cores "
                f"({cm['sku_classification']})"
            )
    else:
        lines.append(f"  SGX MMIO      : SKIPPED ({mmio.get('sgx_mmio_skipped_reason')})")

    lines.extend(
        [
            "",
            f"GATE-0 READY FOR PHASE-2 ACTIVATION: {'YES' if gv['ready_for_phase2_activation'] else 'NO'} "
            f"(fw={gv['firmware_verdict']}, uat_carveouts={'OK' if gv['iboot_uat_carveouts_complete'] else 'MISSING'})",
            "========================================================================",
        ]
    )
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------

def main(argv: list[str] | None = None) -> int:
    _assert_no_m1n1_setup()
    ap = argparse.ArgumentParser(
        description="Read-Only Gate-0 M2 (T8112 / G14G) AGX GPU Hardware & Firmware Probe."
    )
    src_group = ap.add_mutually_exclusive_group()
    src_group.add_argument(
        "--mock",
        action="store_true",
        help="Run offline against a synthetic Mac14,2 T8112 ADT + mock MMIO reader.",
    )
    src_group.add_argument(
        "--adt-dump",
        type=Path,
        default=None,
        help="Run offline against a captured raw Apple Device Tree binary dump.",
    )
    ap.add_argument(
        "--mock-scenario",
        choices=(
            "green_13_5",
            "green_13_5_10core",
            "yellow_12_3",
            "red_14_x",
            "red_15_x",
            "clock_gated",
            "t8132_mac16_13",
        ),
        default="green_13_5",
        help="Scenario to simulate when --mock is set (default: green_13_5).",
    )
    ap.add_argument(
        "--dev",
        default=DEFAULT_DEV,
        help=f"m1n1 USB-C proxy serial device (/dev/cu.usbmodem*; default: {DEFAULT_DEV}).",
    )
    ap.add_argument(
        "--json-out",
        type=Path,
        default=None,
        help="Optional path to write the machine-readable JSON report.",
    )
    ap.add_argument(
        "--save-adt",
        type=Path,
        default=None,
        help="Optional path (live mode) to save the raw ADT binary dump.",
    )
    ap.add_argument(
        "--quiet",
        action="store_true",
        help="Suppress human-readable summary on stdout.",
    )
    args = ap.parse_args(argv)

    if args.mock:
        if args.mock_scenario == "t8132_mac16_13":
            mock_adt = build_mock_t8132_adt()
            parsed_adt = parse_adt_binary(build_adt_binary(mock_adt))
            reader = build_mock_mmio_reader(
                ps_gfx_val=0x000000FF,
                core_mask_0=0x3FF,
                id_version=0x10020000,
                id_counts_1=0x0001010A,
                ps_gfx_addr=0x380700430,
                sgx_base=0x300000000,
                sgx_size=0x04000000,
            )
            report = probe_from_adt(
                parsed_adt,
                read32_fn=reader,
                mode="mock",
                source=f"mock:{args.mock_scenario}",
            )
        else:
            scenario_cfg = {
                "green_13_5": ("iBoot-8422.141.2", 0x000000FF, 0x0FF),
                "green_13_5_10core": ("iBoot-8422.141.2", 0x000000FF, 0x3FF),
                "yellow_12_3": ("iBoot-7459.101.2", 0x000000FF, 0x0FF),
                "red_14_x": ("iBoot-10151.140.19", 0x000000FF, 0x0FF),
                "red_15_x": ("iBoot-11881.81.2", 0x000000FF, 0x0FF),
                "clock_gated": ("iBoot-8422.141.2", 0x00000300, 0x0FF),  # ACTUAL=0 (PWRGATE)
            }
            fw_str, ps_val, core_mask = scenario_cfg[args.mock_scenario]
            mock_adt = build_mock_t8112_adt(firmware_version=fw_str)
            # Round-trip through binary parser so --mock exercises the exact same parser as live/dump
            parsed_adt = parse_adt_binary(build_adt_binary(mock_adt))
            reader = build_mock_mmio_reader(ps_gfx_val=ps_val, core_mask_0=core_mask)
            report = probe_from_adt(
                parsed_adt,
                read32_fn=reader,
                mode="mock",
                source=f"mock:{args.mock_scenario}",
            )
    elif args.adt_dump is not None:
        adt_path = args.adt_dump
        if not adt_path.is_file():
            print(f"ERROR: ADT dump not found: {adt_path}", file=sys.stderr)
            return 2
        parsed_adt = parse_adt_binary(adt_path.read_bytes())
        report = probe_from_adt(
            parsed_adt,
            read32_fn=None,
            mode="adt-dump",
            source=str(adt_path),
        )
    else:
        report = _run_live_probe(args.dev, save_adt=args.save_adt)

    if args.json_out is not None:
        _assert_safe_output_path(args.json_out)
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if not args.quiet:
        print(format_human_summary(report))

    _assert_no_m1n1_setup()
    return 0


if __name__ == "__main__":
    sys.exit(main())

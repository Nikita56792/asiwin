#!/usr/bin/env python3
"""
asiwin_tether.py — Safety-Hardened RAM-Only Tethered m1n1 Loader, Planner & Telemetry Judge
for Native Windows 11 ARM64 Bring-Up on Apple Silicon (T6041 M4 Max, T6040 M4 Pro, T8132 M4 Mac16,13 & T8112 M2 Air).

SAFETY INVARIANTS (HARD-ENFORCED):
  1. RAM-ONLY: Never writes to any block device, SSD partition, NVRAM, or PMU.
  2. NO /dev/* FILE I/O: Refuses any /dev/* path (raw or resolved) and any block/char
     device for artifacts, load plans, trailers, logs, or evidence bundles.
  3. NO m1n1.setup: Never imports `m1n1.setup` or `m1n1.hw.pmu` (`m1n1.setup` calls
     `PMU(u).reset_panic_counter()` on import, issuing a persistent SPMI write).
  4. ZERO-OVERLAP 32 MiB-ALIGNED LOAD MAPS: Every Stage-2 block is validated against
     usable DRAM, pairwise overlaps, VRAM framebuffer, PRAM, and vGIC MMIO windows.
  5. TAMPER-EVIDENT EVIDENCE BUNDLES: Hardware UART sessions are judged automatically
     and sealed with SHA-256 MANIFEST.json in `/Volumes/w11-dev/runs/hw-probes/`.

Subcommands:
  preflight     Validate built artifacts (SHA-256), Python deps, and USB-C serial ports
  plan          Generate & validate 32 MiB-aligned RAM-only load map + WRAMDSK1 trailer
  verdict       Parse hardware UART log and write tamper-evident SHA-256 probe bundle
  verify-bundle Re-hash and re-judge an existing hardware probe bundle
  tether        Safe RAM-only proxy loader (defaults to --dry-run; never imports m1n1.setup)
"""
from __future__ import annotations

import argparse
import dataclasses
import datetime as dt
import glob
import hashlib
import importlib.util
import json
import os
import platform
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Any

# ---------------------------------------------------------------------------
# Constants & Canonical Paths
# ---------------------------------------------------------------------------

W11_ROOT = Path(os.environ.get("W11_ROOT") or Path(__file__).resolve().parent.parent)
W11_DEV = Path(os.environ.get("W11_DEV", "/Volumes/w11-dev"))
W11_IMAGES = Path(os.environ.get("W11_IMAGES", str(W11_DEV / "images")))
W11_RUNS = Path(os.environ.get("W11_RUNS", str(W11_DEV / "runs")))
HW_PROBES_DIR = W11_RUNS / "hw-probes"

SOC_PROFILES_PATH = W11_ROOT / "hardware" / "soc_profiles.json"
T6041_MANIFEST_PATH = W11_ROOT / "hardware" / "t6041_mac16_5.json"

M1N1_ROOT = W11_DEV / "m1n1" / "unified-m1n1-win"
M1N1_BUILD = M1N1_ROOT / "build"
EDK2_OUT = W11_DEV / "edk2" / "out"

MIB = 1024 * 1024
GIB = 1024 * 1024 * 1024
STAGE2_BLOCK = 32 * MIB           # 32 MiB Stage-2 block alignment (16 KiB granule)
PAGE_16K = 16 * 1024
RAMDISK_TRAILER_SIZE = 4096       # 4 KiB trailer at end of ramdisk region (AsiWinRamDiskDxe.c)
RAMDISK_MAGIC = b"WRAMDSK1"       # 8-byte little-endian trailer magic
RAMDISK_MIN_BYTES = 512
ASIBOOT_MAGIC = b"ASIBOOT0"

BUNDLE_FORMAT = "asiwin.hw-probe/1"
BUNDLE_FILES = (
    "capture.log",
    "verdict.json",
    "verdict.txt",
    "host_machine.json",
    "MANIFEST.json",
)

# USB-C / UART call-out serial device hints (macOS built-ins excluded)
SERIAL_HINTS = ("usbmodem", "usbserial", "wchusbserial", "slab", "serial")
IGNORED_PORTS = {
    "cu.Bluetooth-Incoming-Port",
    "cu.debug-console",
    "cu.wlan-debug",
}

ANSI_RE = re.compile(r"\x1b\[[0-9;?=]*[A-Za-z]")


class SafetyError(RuntimeError):
    """Raised when a safety invariant (RAM-only, no /dev/*, overlap, m1n1.setup) is violated."""


class TetherError(RuntimeError):
    """Raised on artifact, bundle, or execution errors."""


# ---------------------------------------------------------------------------
# Safety Enforcement Helpers
# ---------------------------------------------------------------------------

def assert_safe_file_path(path: str | Path, role: str) -> Path:
    """Strictly refuse any /dev/* path (raw or symlink-resolved) and any block/char device."""
    raw_str = str(path)
    p = Path(path).expanduser()
    # Check lexical string before and after resolution (catches /dev/disk0, //dev/null, symlinks)
    norm_raw = os.path.normpath(raw_str)
    if norm_raw == "/dev" or norm_raw.startswith("/dev/"):
        raise SafetyError(f"REFUSED device path for {role}: {raw_str} (RAM-only tool)")

    try:
        resolved = p.resolve(strict=False)
    except OSError:
        resolved = p
    norm_res = os.path.normpath(str(resolved))
    if norm_res == "/dev" or norm_res.startswith("/dev/"):
        raise SafetyError(
            f"REFUSED symlink/resolved device path for {role}: {raw_str} -> {norm_res}"
        )

    if p.exists():
        st = p.stat()
        if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode):
            raise SafetyError(f"REFUSED block/character device for {role}: {raw_str}")
    return p


def assert_safe_serial_device(device: str) -> str:
    """Allow ONLY USB serial call-out TTYs (/dev/cu.<usb-hint>*); refuse all disks/block devices."""
    norm = os.path.normpath(device)
    if not norm.startswith("/dev/cu."):
        raise SafetyError(
            f"REFUSED non-TTY serial device {device!r}: only /dev/cu.* USB-serial ports are allowed"
        )
    name = os.path.basename(norm)
    lower = name.lower()
    if any(bad in lower for bad in ("disk", "nvme", "rdisk", "null", "zero", "mem", "kmem")):
        raise SafetyError(f"REFUSED unsafe device name {device!r}")
    if name in IGNORED_PORTS:
        raise SafetyError(f"REFUSED macOS built-in port {device!r}; connect a USB-C serial/proxy cable")
    if not any(hint in lower for hint in SERIAL_HINTS):
        raise SafetyError(
            f"REFUSED unrecognized serial port {device!r}: expected USB-C proxy/UART "
            f"({', '.join(SERIAL_HINTS)})"
        )
    if os.path.exists(norm):
        st = os.stat(norm)
        if stat.S_ISBLK(st.st_mode):
            raise SafetyError(f"REFUSED block device {device!r}")
    return norm


def assert_no_m1n1_setup() -> None:
    """Hard guard: m1n1.setup issues a persistent PMU SPMI write on import and is BANNED."""
    banned = ("m1n1.setup", "m1n1.hw.pmu")
    loaded = [mod for mod in banned if mod in sys.modules]
    if loaded:
        raise SafetyError(
            f"REFUSED: banned module(s) imported: {', '.join(loaded)} "
            "(m1n1.setup mutates PMU panic counter via SPMI)"
        )


def align_up(value: int, alignment: int) -> int:
    if alignment <= 0 or (alignment & (alignment - 1)) != 0:
        raise ValueError(f"alignment must be a positive power of 2, got {alignment}")
    return (value + alignment - 1) & ~(alignment - 1)


def align_down(value: int, alignment: int) -> int:
    if alignment <= 0 or (alignment & (alignment - 1)) != 0:
        raise ValueError(f"alignment must be a positive power of 2, got {alignment}")
    return value & ~(alignment - 1)


def sha256_file(path: Path) -> tuple[str, int]:
    """Stream-compute SHA-256 hex digest and byte size of a regular file."""
    safe_path = assert_safe_file_path(path, "hash input")
    h = hashlib.sha256()
    total = 0
    with safe_path.open("rb") as f:
        while True:
            chunk = f.read(4 * MIB)
            if not chunk:
                break
            h.update(chunk)
            total += len(chunk)
    return h.hexdigest(), total


def sha256_and_crc32_file(path: Path) -> tuple[str, int, int]:
    """Stream-compute (sha256_hex, ieee_crc32_u32, byte_size) in a single pass."""
    safe_path = assert_safe_file_path(path, "ramdisk hash input")
    h = hashlib.sha256()
    crc = 0
    total = 0
    with safe_path.open("rb") as f:
        while True:
            chunk = f.read(4 * MIB)
            if not chunk:
                break
            h.update(chunk)
            crc = zlib.crc32(chunk, crc)
            total += len(chunk)
    return h.hexdigest(), (crc & 0xFFFFFFFF), total


# ---------------------------------------------------------------------------
# WRAMDSK1 Trailer Builder & Verifier (matches AsiWinRamDiskDxe.c)
# ---------------------------------------------------------------------------

def ramdisk_range_size(image_bytes: int) -> int:
    """Total RAM disk reservation: image + 4 KiB trailer, rounded up to 1 MiB (16 KiB aligned)."""
    if image_bytes < RAMDISK_MIN_BYTES or (image_bytes % 512) != 0:
        raise SafetyError(
            f"ramdisk image size {image_bytes} must be >= {RAMDISK_MIN_BYTES} and 512-byte sector aligned"
        )
    return align_up(image_bytes + RAMDISK_TRAILER_SIZE, MIB)


def build_wramdsk1_trailer(
    image_bytes: int,
    crc32_val: int,
    sha256_hex: str,
) -> bytes:
    """Build the 4096-byte WRAMDSK1 trailer placed at `base + range_size - 4096`.

    Layout (little-endian, verified against AsiWinRamDiskDxe.c & watari-load.py):
      [0..8)    "WRAMDSK1"
      [8..16)   uint64 image_bytes
      [16..20)  uint32 IEEE CRC-32 of image[0..image_bytes)
      [20..52)  32-byte SHA-256 digest of image[0..image_bytes) (informational)
      [52..4096) zero padding
    """
    if image_bytes < RAMDISK_MIN_BYTES or (image_bytes % 512) != 0:
        raise SafetyError(
            f"invalid ramdisk image_bytes={image_bytes}: must be >= 512 and 512-byte aligned"
        )
    sha_raw = bytes.fromhex(sha256_hex)
    if len(sha_raw) != 32:
        raise SafetyError(f"invalid SHA-256 hex length: {len(sha_raw)} bytes")
    head = RAMDISK_MAGIC + struct.pack("<QI", image_bytes, crc32_val & 0xFFFFFFFF) + sha_raw
    return head + (b"\x00" * (RAMDISK_TRAILER_SIZE - len(head)))


def verify_wramdsk1_trailer(
    trailer: bytes,
    *,
    expected_image_bytes: int | None = None,
    expected_crc32: int | None = None,
    expected_sha256: str | None = None,
) -> dict[str, Any]:
    """Parse and validate a 4096-byte WRAMDSK1 trailer."""
    if len(trailer) != RAMDISK_TRAILER_SIZE:
        raise SafetyError(
            f"WRAMDSK1 trailer must be exactly {RAMDISK_TRAILER_SIZE} bytes, got {len(trailer)}"
        )
    if trailer[:8] != RAMDISK_MAGIC:
        raise SafetyError(f"invalid WRAMDSK1 magic: {trailer[:8]!r}")
    image_bytes, crc32_val = struct.unpack_from("<QI", trailer, 8)
    sha_hex = trailer[20:52].hex()
    if any(trailer[52:]):
        raise SafetyError("non-zero padding in WRAMDSK1 trailer bytes [52..4096)")
    if image_bytes < RAMDISK_MIN_BYTES or (image_bytes % 512) != 0:
        raise SafetyError(f"invalid image_bytes in WRAMDSK1 trailer: {image_bytes}")
    if expected_image_bytes is not None and image_bytes != expected_image_bytes:
        raise SafetyError(
            f"WRAMDSK1 image_bytes mismatch: trailer={image_bytes}, expected={expected_image_bytes}"
        )
    if expected_crc32 is not None and crc32_val != (expected_crc32 & 0xFFFFFFFF):
        raise SafetyError(
            f"WRAMDSK1 CRC32 mismatch: trailer=0x{crc32_val:08x}, expected=0x{expected_crc32 & 0xFFFFFFFF:08x}"
        )
    if expected_sha256 is not None and sha_hex.lower() != expected_sha256.lower():
        raise SafetyError(
            f"WRAMDSK1 SHA-256 mismatch: trailer={sha_hex}, expected={expected_sha256}"
        )
    return {
        "magic": RAMDISK_MAGIC.decode("ascii"),
        "image_bytes": image_bytes,
        "crc32": f"0x{crc32_val:08x}",
        "crc32_int": crc32_val,
        "sha256": sha_hex,
        "trailer_bytes": len(trailer),
        "trailer_sha256": hashlib.sha256(trailer).hexdigest(),
    }


# ---------------------------------------------------------------------------
# SoC Hardware Profiles (T6041 M4 Max, T6040 M4 Pro, T8132 M4 Mac16,13 & T8112 M2 Air)
# ---------------------------------------------------------------------------

DEFAULT_SOC_SPECS: dict[str, dict[str, Any]] = {
    "t6041": {
        "soc": "T6041",
        "marketing_name": "Apple M4 Max",
        "model": "Mac16,5",
        "target_type": "J616c",
        "chip_id": 0x6041,
        "pa_bits": 42,
        "dram_base": 0x10000000000,         # 1 TiB alias
        "default_dram_gb": 48,
        "cpus": 16,
        "clusters": 3,
        "cpu_layout": "4E+6P+6P",
        "sptm_mode": "SPTM_EMULATION",
        "aic_version": 3,
        "display": {"width": 3456, "height": 2234, "stride": 3456 * 4},
        "vgic": {
            "window_type": "42-bit",
            "gicd_base": 0x5000000000,
            "gicd_size": 0x10000,
            "gicr_base": 0x5100000000,
            "gicr_stride": 0x20000,
            "gicr_total_size": 0x200000,
            "gits_base": 0x5200000000,
            "gits_size": 0x20000,
        },
        # Captured live from Mac16,5 IODeviceTree (t6041_mac16_5.json)
        "vram_framebuffer": {"base": 0x10BD1474000, "size": 0x72C4000},
        "pram": {"base": 0x10BD9B58000, "size": 0x188000},
        "low_ram_reserve": 512 * MIB,       # iBoot + m1n1 + ADT + heap safety floor
        "top_ram_reserve": 1024 * MIB,      # Firmware / VRAM / PRAM / TZ carveout at top of 48 GiB
        "uefi_filename": "ASI_WIN_EFI-t6041-hvc.fd",
    },
    "t6040": {
        "soc": "T6040",
        "marketing_name": "Apple M4 Pro",
        "model": "Mac16,7",
        "target_type": "J614s",
        "chip_id": 0x6040,
        "pa_bits": 42,
        "dram_base": 0x10000000000,         # 1 TiB alias
        "default_dram_gb": 24,
        "cpus": 14,
        "clusters": 3,
        "cpu_layout": "4E+5P+5P",
        "sptm_mode": "SPTM_EMULATION",
        "aic_version": 3,
        "display": {"width": 3024, "height": 1964, "stride": 3024 * 4},
        "vgic": {
            "window_type": "42-bit",
            "gicd_base": 0x5000000000,
            "gicd_size": 0x10000,
            "gicr_base": 0x5100000000,
            "gicr_stride": 0x20000,
            "gicr_total_size": 0x1C0000,
            "gits_base": 0x5200000000,
            "gits_size": 0x20000,
        },
        "vram_framebuffer": None,
        "pram": None,
        "low_ram_reserve": 512 * MIB,
        "top_ram_reserve": 1024 * MIB,
        "uefi_filename": "ASI_WIN_EFI-t6040-hvc.fd",
    },
    "t8132": {
        "soc": "T8132",
        "marketing_name": "Apple M4",
        "model": "Mac16,13",
        "target_type": "J715AP",
        "chip_id": 0x8132,
        "board_id": 0x2E,
        "pa_bits": 42,
        "dram_base": 0x10000000000,         # 1 TiB alias (42-bit PA)
        "default_dram_gb": 16,
        "cpus": 10,
        "clusters": 2,
        "cpu_layout": "6E+4P",
        "sptm_mode": "SPTM_EMULATION",
        "aic_version": 3,
        "display": {"width": 2880, "height": 1864, "stride": 2880 * 4},
        "vgic": {
            "window_type": "42-bit",
            "gicd_base": 0x5000000000,
            "gicd_size": 0x10000,
            "gicr_base": 0x5100000000,
            "gicr_stride": 0x20000,
            "gicr_total_size": 0x140000,
            "gits_base": 0x5200000000,
            "gits_size": 0x20000,
        },
        # Live Mac16,13 (J715AP / T8132) verified CPU-physical MMIO windows
        "mmio": {
            "aic": {"base": "0x381000000", "size": "0x1cc000"},
            "wdt": {"base": "0x3882b0000", "size": "0x4000"},
            "uart0": {"base": "0x3ad200000", "size": "0x4000"},
            "pmgr": {"base": "0x380700000", "size": "0xcc000"},
            "ans_asc": {"base": "0x481600000", "size": "0x88000"},
            "ans_nvmmu": {"base": "0x485cc0000", "size": "0x60000"},
            "ans_nvme": {"base": "0x4c5cc0000", "size": "0x10000"},
            "sart_ans": {"base": "0x485c50000", "size": "0xc000"},
            "smc": {"base": "0x38c600000", "size": "0x88000"},
            "aop": {"base": "0x390600000", "size": "0x88000"},
            "mtp": {"base": "0x394600000", "size": "0x88000"},
            "dockchannel_mtp": {"base": "0x394b00000", "size": "0x1000"},
            "usb_drd0": {"base": "0x402280000", "size": "0x11800"},
            "usb_drd1": {"base": "0x40a280000", "size": "0x11800"},
            "dart_usb0": {"base": "0x402f00000", "size": "0xc000"},
            "dart_usb1": {"base": "0x40af00000", "size": "0xc000"},
            "apcie": {"base": "0x1cb0000000", "size": "0x10000000"},
            "dart_apcie0": {"base": "0x490000000", "size": "0x20000"},
            "disp0": {"base": "0x308000000", "size": "0xc20000"},
            "dcp": {"base": "0x30ae00000", "size": "0x88000"},
            "dart_disp0": {"base": "0x30a300000", "size": "0xc000"},
            "dart_dcp": {"base": "0x30a340000", "size": "0x20000"},
            "sgx": {"base": "0x300000000", "size": "0x4000000"},
            "sgx_aux": {"base": "0x300d00000", "size": "0x180000"},
            "ane": {"base": "0x500000000", "size": "0x2000000"},
            "isp": {"base": "0x48c000000", "size": "0x3ff0000"},
            "ave": {"base": "0x421100000", "size": "0x45c000"},
        },
        # Live Mac16,13 (J715AP / T8132) verified DCP framebuffer (2880x1864, stride 11520 -> 0x1480000 B)
        "vram_framebuffer": {"base": 0x103E0BB0000, "size": 0x1480000},
        "pram": None,
        "low_ram_reserve": 256 * MIB,       # iBoot + m1n1 + ADT safety floor
        "top_ram_reserve": 512 * MIB,       # Display VRAM + PRAM + SPTM/TZ carveout at top of 16 GiB
        "uefi_filename": "ASI_WIN_EFI-t8132-hvc.fd",
    },
    "t8112": {
        "soc": "T8112",
        "marketing_name": "Apple M2",
        "model": "Mac14,2",
        "target_type": "J413",
        "chip_id": 0x8112,
        "pa_bits": 36,
        "dram_base": 0x800000000,           # 32 GiB base
        "default_dram_gb": 16,
        "cpus": 8,
        "clusters": 2,
        "cpu_layout": "4E+4P",
        "sptm_mode": "NATIVE_NO_SPTM",
        "aic_version": 2,
        "display": {"width": 2560, "height": 1664, "stride": 2560 * 4},
        "vgic": {
            "window_type": "36-bit",
            "gicd_base": 0xF00000000,
            "gicd_size": 0x10000,
            "gicr_base": 0xF10000000,
            "gicr_stride": 0x20000,
            "gicr_total_size": 0x100000,
            "gits_base": 0xF20000000,
            "gits_size": 0x20000,
        },
        # J413 / T8112 places VRAM + PRAM near top of 16 GiB RAM (0xB_E000_0000..0xC_0000_0000)
        "vram_framebuffer": None,
        "pram": None,
        "low_ram_reserve": 256 * MIB,       # iBoot + m1n1 + ADT safety floor
        "top_ram_reserve": 512 * MIB,       # Display VRAM + PRAM + TZ carveout at top of 16 GiB
        "uefi_filename": "ASI_WIN_EFI-t8112-hvc.fd",
    },
}


def load_soc_spec(soc: str) -> dict[str, Any]:
    """Load SoC specification, enriching defaults from hardware/soc_profiles.json & t6041_mac16_5.json."""
    key = soc.lower().strip()
    if key not in DEFAULT_SOC_SPECS:
        raise TetherError(f"unsupported SoC {soc!r}; supported: {', '.join(sorted(DEFAULT_SOC_SPECS))}")
    spec = json.loads(json.dumps(DEFAULT_SOC_SPECS[key]))  # deep copy

    if SOC_PROFILES_PATH.is_file():
        try:
            profiles = json.loads(SOC_PROFILES_PATH.read_text(encoding="utf-8"))
            entry = (profiles.get("socs") or {}).get(key)
            if entry:
                spec["pa_bits"] = int(entry.get("pa_bits", spec["pa_bits"]))
                spec["dram_base"] = int(entry["dram_base"], 0)
                spec["chip_id"] = int(entry["chip_id"], 0)
                cpus = entry.get("cpus") or {}
                spec["cpus"] = int(cpus.get("max_cores", spec["cpus"]))
                spec["clusters"] = int(cpus.get("clusters", spec["clusters"]))
                vgic = entry.get("vgic") or {}
                if vgic.get("gicd_base"):
                    spec["vgic"]["gicd_base"] = int(vgic["gicd_base"], 0)
                if vgic.get("gicr_base"):
                    spec["vgic"]["gicr_base"] = int(vgic["gicr_base"], 0)
                if vgic.get("gicr_stride"):
                    spec["vgic"]["gicr_stride"] = int(vgic["gicr_stride"], 0)
                if vgic.get("gits_base"):
                    spec["vgic"]["gits_base"] = int(vgic["gits_base"], 0)
        except (OSError, ValueError, KeyError, json.JSONDecodeError):
            pass

    if key == "t6041" and T6041_MANIFEST_PATH.is_file():
        try:
            m = json.loads(T6041_MANIFEST_PATH.read_text(encoding="utf-8"))
            plat = m.get("platform") or {}
            dram = plat.get("dram") or {}
            if dram.get("base"):
                spec["dram_base"] = int(dram["base"], 0)
            if dram.get("size_gb"):
                spec["default_dram_gb"] = int(dram["size_gb"])
            vram = plat.get("vram_framebuffer")
            if vram and vram.get("base") and vram.get("size"):
                spec["vram_framebuffer"] = {
                    "base": int(vram["base"], 0),
                    "size": int(vram["size"], 0),
                }
            pram = plat.get("pram")
            if pram and pram.get("base") and pram.get("size"):
                spec["pram"] = {
                    "base": int(pram["base"], 0),
                    "size": int(pram["size"], 0),
                }
        except (OSError, ValueError, KeyError, json.JSONDecodeError):
            pass

    return spec


# ---------------------------------------------------------------------------
# Serial Port Discovery
# ---------------------------------------------------------------------------

def list_serial_ports() -> list[dict[str, Any]]:
    """Enumerate macOS /dev/cu.* devices, flagging USB-C serial / m1n1 proxy ports."""
    rows: list[dict[str, Any]] = []
    for dev in sorted(glob.glob("/dev/cu.*")):
        name = os.path.basename(dev)
        if name in IGNORED_PORTS:
            continue
        lower = name.lower()
        likely = any(h in lower for h in SERIAL_HINTS)
        rows.append({"device": dev, "name": name, "likely_usb_serial": likely})
    rows.sort(key=lambda r: (not r["likely_usb_serial"], str(r["device"])))
    return rows


# ---------------------------------------------------------------------------
# Subcommand 1: preflight
# ---------------------------------------------------------------------------

def default_artifact_specs(soc: str = "all") -> list[dict[str, Any]]:
    """Canonical built artifact list for preflight validation."""
    items: list[dict[str, Any]] = [
        {
            "name": "m1n1.macho",
            "path": M1N1_BUILD / "m1n1.macho",
            "role": "m1n1 Mach-O tethered proxy stage",
            "required_for": ("t6041", "t6040", "t8132", "t8112", "all"),
            "check_asiboot": False,
        },
        {
            "name": "m1n1.bin",
            "path": M1N1_BUILD / "m1n1.bin",
            "role": "m1n1 raw binary stage",
            "required_for": ("t6041", "t6040", "t8132", "t8112", "all"),
            "check_asiboot": False,
        },
        {
            "name": "ASI_WIN_EFI-t6041-hvc.fd",
            "path": EDK2_OUT / "ASI_WIN_EFI-t6041-hvc.fd",
            "role": "EDK2 UEFI firmware for M4 Max (T6041 / Mac16,5)",
            "required_for": ("t6041", "all"),
            "check_asiboot": False,
        },
        {
            "name": "ASI_WIN_EFI-t6040-hvc.fd",
            "path": EDK2_OUT / "ASI_WIN_EFI-t6040-hvc.fd",
            "role": "EDK2 UEFI firmware for M4 Pro (T6040 / Mac16,7)",
            "required_for": ("t6040", "all"),
            "check_asiboot": False,
        },
        {
            "name": "ASI_WIN_EFI-t8132-hvc.fd",
            "path": EDK2_OUT / "ASI_WIN_EFI-t8132-hvc.fd",
            "role": "EDK2 UEFI firmware for M4 Air 15\" (T8132 / Mac16,13)",
            "required_for": ("t8132", "all"),
            "check_asiboot": False,
        },
        {
            "name": "ASI_WIN_EFI-t8112-hvc.fd",
            "path": EDK2_OUT / "ASI_WIN_EFI-t8112-hvc.fd",
            "role": "EDK2 UEFI firmware for M2 Air (T8112 / Mac14,2)",
            "required_for": ("t8112", "all"),
            "check_asiboot": False,
        },
        {
            "name": "winram.img",
            "path": W11_IMAGES / "winram.img",
            "role": "RAM-only Windows 11 ARM64 boot image (L3)",
            "required_for": ("t6041", "t6040", "t8132", "t8112", "all"),
            "check_sidecar": True,
            "check_asiboot": False,
        },
        {
            "name": "asiwin-t6041-boot.bin",
            "path": W11_IMAGES / "asiwin-t6041-boot.bin",
            "role": "Standalone ASIBOOT0 dual-boot image (L5)",
            "required_for": ("t6041", "all"),
            "check_asiboot": True,
        },
    ]
    key = soc.lower().strip()
    return [it for it in items if key in it["required_for"]]


def _check_sidecar_sha256(path: Path, actual_sha: str) -> tuple[str, str]:
    sidecar = Path(str(path) + ".sha256")
    if not sidecar.is_file():
        return "no-sidecar", ""
    first = sidecar.read_text(encoding="utf-8", errors="replace").splitlines()
    if not first:
        return "invalid-sidecar", ""
    m = re.match(r"^\s*([0-9a-fA-F]{64})\b", first[0])
    if not m:
        return "invalid-sidecar", ""
    expected = m.group(1).lower()
    return ("match" if expected == actual_sha.lower() else "mismatch"), expected


def _check_asiboot_magic(path: Path) -> bool:
    """Verify ASIBOOT0 manifest magic exists on a 16 KiB boundary."""
    data = path.read_bytes()
    for off in range(0, len(data) - len(ASIBOOT_MAGIC) + 1, PAGE_16K):
        if data.startswith(ASIBOOT_MAGIC, off):
            return True
    return False


def run_preflight(
    *,
    soc: str = "all",
    artifact_overrides: list[dict[str, Any]] | None = None,
    m1n1_proxyclient_dir: Path | None = None,
    ports_override: list[dict[str, Any]] | None = None,
    require_usb: bool = False,
) -> dict[str, Any]:
    """Validate artifacts (SHA-256 + sidecars + ASIBOOT0), Python deps, and USB-C serial presence."""
    assert_no_m1n1_setup()

    specs = artifact_overrides if artifact_overrides is not None else default_artifact_specs(soc)
    artifact_results: list[dict[str, Any]] = []
    artifact_failures: list[str] = []

    for item in specs:
        p = assert_safe_file_path(item["path"], f"artifact {item['name']}")
        rec: dict[str, Any] = {
            "name": item["name"],
            "path": str(p),
            "role": item.get("role", ""),
            "exists": p.is_file(),
            "size_bytes": 0,
            "sha256": "",
            "status": "missing",
        }
        if p.is_file():
            digest, size = sha256_file(p)
            rec["size_bytes"] = size
            rec["sha256"] = digest
            if size == 0:
                rec["status"] = "empty"
                artifact_failures.append(f"{item['name']}: file is empty")
            else:
                rec["status"] = "ok"
            if item.get("check_sidecar") and rec["status"] == "ok":
                sc_status, sc_want = _check_sidecar_sha256(p, digest)
                rec["sidecar_status"] = sc_status
                if sc_want:
                    rec["sidecar_sha256"] = sc_want
                if sc_status == "mismatch":
                    rec["status"] = "sidecar-mismatch"
                    artifact_failures.append(
                        f"{item['name']}: SHA-256 {digest} != sidecar {sc_want}"
                    )
            if item.get("check_asiboot") and rec["status"] == "ok":
                has_magic = _check_asiboot_magic(p)
                rec["asiboot0_magic"] = has_magic
                if not has_magic:
                    rec["status"] = "invalid-asiboot0"
                    artifact_failures.append(f"{item['name']}: missing ASIBOOT0 manifest header")
        else:
            artifact_failures.append(f"{item['name']}: missing at {p}")
        artifact_results.append(rec)

    # Python dependencies (pyserial, construct)
    deps: dict[str, Any] = {}
    dep_failures: list[str] = []
    for mod_name, label in (("serial", "pyserial"), ("construct", "construct")):
        found = importlib.util.find_spec(mod_name) is not None
        deps[label] = {"available": found, "module": mod_name}
        if not found:
            dep_failures.append(f"Python package '{label}' ({mod_name}) not installed")

    pc_dir = m1n1_proxyclient_dir or (M1N1_ROOT / "proxyclient")
    proxy_py = pc_dir / "m1n1" / "proxy.py"
    deps["m1n1_proxyclient"] = {
        "available": proxy_py.is_file(),
        "path": str(pc_dir),
        "m1n1_setup_banned": True,
    }
    if not proxy_py.is_file():
        dep_failures.append(f"m1n1 proxyclient missing at {proxy_py}")

    # USB-C serial device presence
    ports = ports_override if ports_override is not None else list_serial_ports()
    likely_ports = [r for r in ports if r.get("likely_usb_serial")]
    usb_present = bool(likely_ports)

    warnings: list[str] = []
    failures = list(artifact_failures) + list(dep_failures)
    if not usb_present:
        msg = "no USB-C serial / m1n1 proxy device found in /dev/cu.* (connect target Mac before L1+)"
        if require_usb:
            failures.append(msg)
        else:
            warnings.append(msg)

    return {
        "schema": "asiwin.preflight/1",
        "timestamp_utc": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
        "soc": soc,
        "ram_only_enforced": True,
        "m1n1_setup_imported": "m1n1.setup" in sys.modules,
        "artifacts": artifact_results,
        "dependencies": deps,
        "serial_ports": {
            "all": ports,
            "likely_usb_serial": likely_ports,
            "usb_present": usb_present,
        },
        "artifacts_ok": not artifact_failures,
        "deps_ok": not dep_failures,
        "ready_offline": (not artifact_failures) and (not dep_failures),
        "ready_for_tether": (not artifact_failures) and (not dep_failures) and usb_present,
        "ok": not failures,
        "failures": failures,
        "warnings": warnings,
    }


def format_preflight(report: dict[str, Any]) -> str:
    lines = [
        f"=== ASIWIN Hardware Bring-Up Preflight (soc={report['soc']}, RAM-only=ENFORCED) ===",
        "",
        "Artifacts:",
    ]
    for a in report["artifacts"]:
        size_mb = a["size_bytes"] / MIB
        tag = a["status"].upper()
        extra = ""
        if a.get("sidecar_status"):
            extra += f" sidecar={a['sidecar_status']}"
        if "asiboot0_magic" in a:
            extra += f" asiboot0={'OK' if a['asiboot0_magic'] else 'BAD'}"
        sha_short = a["sha256"][:16] + "..." if a["sha256"] else "-"
        lines.append(
            f"  [{tag:16}] {a['name']:26} {size_mb:7.2f} MiB  sha256={sha_short}{extra}"
        )
    lines.append("")
    lines.append("Dependencies:")
    for name, info in report["dependencies"].items():
        tag = "OK" if info["available"] else "MISSING"
        lines.append(f"  [{tag:7}] {name}")
    lines.append("")
    sp = report["serial_ports"]
    if sp["usb_present"]:
        devs = ", ".join(r["device"] for r in sp["likely_usb_serial"])
        lines.append(f"USB-C Serial: [PRESENT] {devs}")
    else:
        lines.append("USB-C Serial: [ABSENT ] No /dev/cu.usbmodem* or USB-UART adapter attached")
    if report["warnings"]:
        lines.append("")
        for w in report["warnings"]:
            lines.append(f"  WARN: {w}")
    if report["failures"]:
        lines.append("")
        for f in report["failures"]:
            lines.append(f"  FAIL: {f}")
    lines.append("")
    verdict_str = (
        "READY FOR LIVE TETHER"
        if report["ready_for_tether"]
        else ("READY OFFLINE (connect USB-C cable for L1+)" if report["ready_offline"] else "FAILED")
    )
    lines.append(f"Preflight status: {verdict_str}")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Subcommand 2: plan (32 MiB-aligned RAM-only load map + overlap validator)
# ---------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class MemoryRegion:
    name: str
    base: int
    size: int
    alignment: int
    kind: str  # "load" | "reserve" | "mmio"
    note: str = ""

    @property
    def end(self) -> int:
        return self.base + self.size

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "base": f"0x{self.base:x}",
            "end": f"0x{self.end:x}",
            "size": f"0x{self.size:x}",
            "size_mib": round(self.size / MIB, 3),
            "alignment": f"0x{self.alignment:x}",
            "kind": self.kind,
            "note": self.note,
        }


def validate_load_map(
    regions: list[MemoryRegion],
    *,
    dram_base: int,
    dram_size: int,
    avoid_regions: list[MemoryRegion] | None = None,
) -> list[str]:
    """Verify zero overlaps, exact alignment, and full DRAM containment for all load regions.

    Raises SafetyError on any violation; returns human-readable verification lines on success.
    """
    dram_end = dram_base + dram_size
    avoids = avoid_regions or []
    errors: list[str] = []

    if dram_size <= 0 or dram_base <= 0:
        raise SafetyError(f"invalid DRAM window: base=0x{dram_base:x}, size=0x{dram_size:x}")

    for r in regions:
        if r.size <= 0:
            errors.append(f"region {r.name!r} has non-positive size {r.size}")
        if r.base < dram_base or r.end > dram_end:
            errors.append(
                f"region {r.name!r} [0x{r.base:x}..0x{r.end:x}) lies outside DRAM "
                f"[0x{dram_base:x}..0x{dram_end:x})"
            )
        if r.alignment > 0 and (r.base % r.alignment) != 0:
            errors.append(
                f"region {r.name!r} base 0x{r.base:x} is not 0x{r.alignment:x}-aligned"
            )
        if r.kind == "load" and (r.size % PAGE_16K) != 0:
            errors.append(
                f"load region {r.name!r} size 0x{r.size:x} is not 16 KiB aligned"
            )

    # Pairwise overlap check across all load regions
    for i in range(len(regions)):
        a = regions[i]
        for j in range(i + 1, len(regions)):
            b = regions[j]
            if a.base < b.end and b.base < a.end:
                errors.append(
                    f"OVERLAP between {a.name!r} [0x{a.base:x}..0x{a.end:x}) "
                    f"and {b.name!r} [0x{b.base:x}..0x{b.end:x})"
                )

    # Overlap check against reserved/avoid ranges (iBoot low RAM, VRAM, PRAM, vGIC MMIO)
    for r in regions:
        for av in avoids:
            if r.base < av.end and av.base < r.end:
                errors.append(
                    f"OVERLAP between {r.name!r} [0x{r.base:x}..0x{r.end:x}) "
                    f"and reserved/MMIO {av.name!r} [0x{av.base:x}..0x{av.end:x})"
                )

    if errors:
        raise SafetyError("Load map validation FAILED:\n  - " + "\n  - ".join(errors))

    return [
        f"OK {r.name:16} [0x{r.base:x} .. 0x{r.end:x}) ({r.size / MIB:7.2f} MiB, align=0x{r.alignment:x})"
        for r in regions
    ]


def build_load_plan(
    soc: str,
    *,
    mode: str = "selftest",
    dram_gb: int | None = None,
    uefi_path: Path | None = None,
    m1n1_path: Path | None = None,
    winram_path: Path | None = None,
    winram_bytes_override: int | None = None,
    winram_crc32_override: int | None = None,
    winram_sha256_override: str | None = None,
) -> dict[str, Any]:
    """Compute a deterministic, 32 MiB-aligned, zero-overlap RAM-only load plan."""
    assert_no_m1n1_setup()
    if mode not in ("selftest", "winram", "trace"):
        raise TetherError(f"unsupported plan mode {mode!r}; expected selftest|winram|trace")

    spec = load_soc_spec(soc)
    dram_base = int(spec["dram_base"])
    total_gb = int(dram_gb if dram_gb is not None else spec["default_dram_gb"])
    dram_size = total_gb * GIB
    dram_end = dram_base + dram_size

    # Resolve artifact paths safely (refuse /dev/*)
    u_path = assert_safe_file_path(
        uefi_path if uefi_path is not None else (EDK2_OUT / spec["uefi_filename"]),
        "UEFI FD",
    )
    m_path = assert_safe_file_path(
        m1n1_path if m1n1_path is not None else (M1N1_BUILD / "m1n1.macho"),
        "m1n1 Mach-O",
    )
    w_path = assert_safe_file_path(
        winram_path if winram_path is not None else (W11_IMAGES / "winram.img"),
        "winram.img",
    )

    uefi_size = u_path.stat().st_size if u_path.is_file() else 3 * MIB
    if uefi_size <= 0 or uefi_size > STAGE2_BLOCK:
        raise SafetyError(
            f"UEFI FD size ({uefi_size} bytes) must fit inside one 32 MiB Stage-2 block"
        )
    m1n1_size = m_path.stat().st_size if m_path.is_file() else 2 * MIB

    # Build reserved/avoid regions
    low_reserve = align_up(int(spec["low_ram_reserve"]), STAGE2_BLOCK)
    top_reserve = align_up(int(spec["top_ram_reserve"]), STAGE2_BLOCK)

    avoid_regions: list[MemoryRegion] = [
        MemoryRegion(
            name="iboot_m1n1_low",
            base=dram_base,
            size=low_reserve,
            alignment=STAGE2_BLOCK,
            kind="reserve",
            note="iBoot, ADT, m1n1 Mach-O, and low-RAM firmware structures",
        ),
        MemoryRegion(
            name="top_firmware_carveout",
            base=dram_end - top_reserve,
            size=top_reserve,
            alignment=STAGE2_BLOCK,
            kind="reserve",
            note="VRAM framebuffer, PRAM, TrustZone/SPTM top-of-DRAM carveout",
        ),
    ]

    vgic = spec["vgic"]
    avoid_regions.extend([
        MemoryRegion(
            name="vgic_gicd_mmio",
            base=int(vgic["gicd_base"]),
            size=int(vgic["gicd_size"]),
            alignment=PAGE_16K,
            kind="mmio",
            note=f"vGICv3 Distributor ({vgic['window_type']})",
        ),
        MemoryRegion(
            name="vgic_gicr_mmio",
            base=int(vgic["gicr_base"]),
            size=int(vgic["gicr_total_size"]),
            alignment=PAGE_16K,
            kind="mmio",
            note=f"vGICv3 Redistributors ({spec['cpus']} cores, stride=0x{int(vgic['gicr_stride']):x})",
        ),
        MemoryRegion(
            name="vgic_gits_mmio",
            base=int(vgic["gits_base"]),
            size=int(vgic["gits_size"]),
            alignment=PAGE_16K,
            kind="mmio",
            note="vGICv3 ITS MMIO window",
        ),
    ])

    if spec.get("vram_framebuffer") and total_gb == spec["default_dram_gb"]:
        vf = spec["vram_framebuffer"]
        avoid_regions.append(
            MemoryRegion(
                name="vram_framebuffer",
                base=int(vf["base"]),
                size=int(vf["size"]),
                alignment=PAGE_16K,
                kind="reserve",
                note="Live DCP framebuffer from IODeviceTree",
            )
        )
    if spec.get("pram") and total_gb == spec["default_dram_gb"]:
        pr = spec["pram"]
        avoid_regions.append(
            MemoryRegion(
                name="pram_carveout",
                base=int(pr["base"]),
                size=int(pr["size"]),
                alignment=PAGE_16K,
                kind="reserve",
                note="Live PRAM carveout from IODeviceTree",
            )
        )

    # Allocate load regions sequentially on 32 MiB boundaries starting right above low_reserve
    cursor = align_up(dram_base + low_reserve, STAGE2_BLOCK)
    regions: list[MemoryRegion] = []

    def alloc(name: str, size: int, note: str, alignment: int = STAGE2_BLOCK) -> MemoryRegion:
        nonlocal cursor
        base = align_up(cursor, alignment)
        reg = MemoryRegion(
            name=name,
            base=base,
            size=size,
            alignment=alignment,
            kind="load",
            note=note,
        )
        regions.append(reg)
        cursor = align_up(base + size, STAGE2_BLOCK)
        return reg

    # 1. Prepared FDT block (32 MiB slot, 32 MiB aligned for clean Stage-2 mapping)
    fdt_reg = alloc(
        "prepared_fdt",
        STAGE2_BLOCK,
        "Prepared FDT (ADT -> FDT + chosen bootargs + reserved-memory)",
    )

    # 2. UEFI firmware block (32 MiB Stage-2 block)
    uefi_reg = alloc(
        "uefi_fd",
        STAGE2_BLOCK,
        f"{u_path.name} ({uefi_size:,} bytes) loaded at base of 32 MiB Stage-2 block",
    )

    # 3. EDK2 / guest scratch workspace (64 MiB Stage-2 aligned)
    alloc(
        "uefi_workspace",
        2 * STAGE2_BLOCK,
        "EDK2 DXE stack/heap and ACPI/SMBIOS table workspace",
    )

    # 4. Mode-specific RAM regions
    trailer_info: dict[str, Any] | None = None
    ramdisk_reg: MemoryRegion | None = None
    trace_reg: MemoryRegion | None = None

    if mode == "winram":
        if winram_bytes_override is not None:
            rd_bytes = int(winram_bytes_override)
            rd_crc = int(winram_crc32_override if winram_crc32_override is not None else 0)
            rd_sha = str(winram_sha256_override or ("00" * 32))
            rd_source = "<override>"
        elif w_path.is_file():
            rd_sha, rd_crc, rd_bytes = sha256_and_crc32_file(w_path)
            rd_source = str(w_path)
        else:
            raise TetherError(f"winram mode requested, but {w_path} does not exist")

        rd_range = ramdisk_range_size(rd_bytes)
        rd_alloc_size = align_up(rd_range, STAGE2_BLOCK)
        ramdisk_reg = alloc(
            "winram_ramdisk",
            rd_alloc_size,
            f"Windows 11 RAM-only disk ({rd_bytes:,} B image + 4 KiB WRAMDSK1 trailer)",
        )
        trailer_bytes = build_wramdsk1_trailer(rd_bytes, rd_crc, rd_sha)
        trailer_parsed = verify_wramdsk1_trailer(
            trailer_bytes,
            expected_image_bytes=rd_bytes,
            expected_crc32=rd_crc,
            expected_sha256=rd_sha,
        )
        trailer_addr = ramdisk_reg.base + rd_range - RAMDISK_TRAILER_SIZE
        trailer_info = {
            **trailer_parsed,
            "source_path": rd_source,
            "ramdisk_base": f"0x{ramdisk_reg.base:x}",
            "ramdisk_range_size": f"0x{rd_range:x}",
            "ramdisk_alloc_size": f"0x{rd_alloc_size:x}",
            "trailer_phys_addr": f"0x{trailer_addr:x}",
            "fdt_reserved_memory_compatible": "asi,ramdisk",
            "fdt_reg_cells": [f"0x{ramdisk_reg.base:x}", f"0x{rd_range:x}"],
        }
    elif mode == "trace":
        trace_reg = alloc(
            "hv_trace_ring",
            STAGE2_BLOCK,
            "Volatile 32 MiB RAM telemetry ring for hv_win / SPTM_EMULATION tracing",
        )

    # Validate strict containment & zero overlaps!
    checks = validate_load_map(
        regions,
        dram_base=dram_base,
        dram_size=dram_size,
        avoid_regions=avoid_regions,
    )

    bootargs_parts = [
        f"asiwin.soc={spec['soc'].lower()}",
        f"asiwin.mode={mode}",
        f"asiwin.uefi=0x{uefi_reg.base:x}",
        f"asiwin.fdt=0x{fdt_reg.base:x}",
        "asiwin.ram_only=1",
    ]
    if ramdisk_reg is not None and trailer_info is not None:
        bootargs_parts.append(
            f"asiwin.ramdisk={trailer_info['ramdisk_base']},{trailer_info['ramdisk_range_size']}"
        )
    if trace_reg is not None:
        bootargs_parts.append(f"asiwin.trace=0x{trace_reg.base:x},0x{trace_reg.size:x}")

    plan_core: dict[str, Any] = {
        "schema": "asiwin.load-plan/1",
        "ram_only": True,
        "safety_invariants": {
            "forbids_disk_writes": True,
            "forbids_nvram_writes": True,
            "forbids_m1n1_setup_pmu_mutation": True,
            "stage2_block_alignment_bytes": STAGE2_BLOCK,
            "zero_region_overlaps_verified": True,
        },
        "target": {
            "soc": spec["soc"],
            "marketing_name": spec["marketing_name"],
            "model": spec["model"],
            "target_type": spec["target_type"],
            "chip_id": f"0x{int(spec['chip_id']):x}",
            "pa_bits": int(spec["pa_bits"]),
            "cpus": int(spec["cpus"]),
            "clusters": int(spec["clusters"]),
            "cpu_layout": spec["cpu_layout"],
            "aic_version": int(spec["aic_version"]),
            "sptm_mode": spec["sptm_mode"],
            **({"display": spec["display"]} if spec.get("display") else {}),
            **({"mmio": spec["mmio"]} if spec.get("mmio") else {}),
        },
        "mode": mode,
        "dram": {
            "base": f"0x{dram_base:x}",
            "end": f"0x{dram_end:x}",
            "size": f"0x{dram_size:x}",
            "size_gb": total_gb,
        },
        "vgic_mmio": {
            "window_type": vgic["window_type"],
            "gicd_base": f"0x{int(vgic['gicd_base']):x}",
            "gicr_base": f"0x{int(vgic['gicr_base']):x}",
            "gicr_stride": f"0x{int(vgic['gicr_stride']):x}",
            "gits_base": f"0x{int(vgic['gits_base']):x}",
        },
        "artifacts": {
            "m1n1_macho": {"path": str(m_path), "exists": m_path.is_file(), "size_bytes": m1n1_size},
            "uefi_fd": {"path": str(u_path), "exists": u_path.is_file(), "size_bytes": uefi_size},
        },
        "regions": [r.to_dict() for r in regions],
        "avoid_regions": [r.to_dict() for r in avoid_regions],
        "bootargs": " ".join(bootargs_parts),
        "ramdisk_trailer": trailer_info,
        "validation_checks": checks,
    }

    canonical = json.dumps(plan_core, sort_keys=True, separators=(",", ":")).encode("utf-8")
    plan_core["plan_sha256"] = hashlib.sha256(canonical).hexdigest()
    return plan_core


def format_plan(plan: dict[str, Any]) -> str:
    t = plan["target"]
    d = plan["dram"]
    lines = [
        f"=== ASIWIN RAM-Only Load Plan: {t['soc']} ({t['marketing_name']} / {t['model']}) ===",
        f"  Mode        : {plan['mode']}   SPTM: {t['sptm_mode']}   PA: {t['pa_bits']}-bit   CPUs: {t['cpus']} ({t['cpu_layout']})",
        f"  DRAM Window : {d['base']} .. {d['end']} ({d['size_gb']} GiB)",
        f"  vGIC Window : GICD={plan['vgic_mmio']['gicd_base']} GICR={plan['vgic_mmio']['gicr_base']} GITS={plan['vgic_mmio']['gits_base']}",
        f"  Plan SHA256 : {plan['plan_sha256']}",
        "",
        "Load Regions (32 MiB Stage-2 aligned, zero overlap verified):",
    ]
    for r in plan["regions"]:
        lines.append(
            f"  {r['name']:16} {r['base']:>14} .. {r['end']:<14} ({r['size_mib']:7.2f} MiB)  {r['note']}"
        )
    if plan.get("ramdisk_trailer"):
        tr = plan["ramdisk_trailer"]
        lines.extend([
            "",
            "WRAMDSK1 RAM-Disk Trailer:",
            f"  Image size  : {tr['image_bytes']:,} bytes   CRC32={tr['crc32']}   SHA256={tr['sha256'][:24]}...",
            f"  Range       : base={tr['ramdisk_base']} size={tr['ramdisk_range_size']} trailer@{tr['trailer_phys_addr']}",
        ])
    lines.extend([
        "",
        f"Bootargs: {plan['bootargs']}",
    ])
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Subcommand 3: verdict & verify-bundle (UART Judge + Tamper-Evident Bundle)
# ---------------------------------------------------------------------------

RE_ACPI_SUMMARY = re.compile(
    r"\[ASIWIN-ACPI\]\s+Installed\s+.*profile=(\S+)\s+cpus=(\d+)\s+clusters=(\d+).*gicd=(0x[0-9a-fA-F]+)\s+gicr=(0x[0-9a-fA-F]+)"
)
RE_ACPI_ERROR = re.compile(r"\[ASIWIN-ACPI\]\s+ERROR:\s*(.*)")
RE_SMBIOS = re.compile(
    r"\[ASIWIN-SMBIOS\]\s+Installed\s+SMBIOS\s+3\.0.*product=(\S+)\s+board=(\S+)"
)
RE_VGIC_PASS = re.compile(
    r"\[VGIC-SELFTEST\]\s+PASS\s+\(checks=(\d+),\s*gaps=(\d+),\s*cores=(\d+),\s*dist=(0x[0-9a-fA-F]+),\s*redist=(0x[0-9a-fA-F]+)\)"
)
RE_VGIC_FAIL = re.compile(r"\[VGIC-SELFTEST\]\s+FAIL\s*\((.*)\)")
RE_VGIC_SUMMARY = re.compile(
    r"vgic:\s+summary:\s+pass=(\d+)\s+fail=(\d+)\s+gap=(\d+)\s+skip=(\d+)\s+cores=(\d+)"
)
RE_VGIC_CHECK = re.compile(r"vgic:\s+\[(PASS|FAIL|GAP |SKIP)\]\s+([^:]+):\s*(.*)")
RE_RAMDISK_REG = re.compile(
    r"\[ASIWIN-RAMDISK\]\s+Registered\s+RAM\s+disk\s+@\s+(0x[0-9a-fA-F]+)\s+\((\d+)\s+bytes\):\s*(\S+)"
)
RE_RAMDISK_ERR = re.compile(r"\[ASIWIN-RAMDISK\]\s+(CRC-32 mismatch.*|No WRAMDSK1.*|Invalid range.*)")
RE_LOADING_FILES = re.compile(r"Loading\s+files\.{2,3}", re.IGNORECASE)
RE_HV_VGIC = re.compile(
    r"HV\s+(?:WIN\s+)?vGIC:\s+(\d+)\s+CPUs,\s+(\d+)-bit\s+PA,\s+(?:GICD|dist)=(0x[0-9a-fA-F]+),?\s+(?:GICR|redist)=(0x[0-9a-fA-F]+)"
)
RE_HV_PSCI = re.compile(
    r"HV\s+WIN\s+PSCI:\s+chip\s+(0x[0-9a-fA-F]+)\s+->\s+(\d+)\s+CPUs\s+\((\d+)E\s*\+\s*(\d+)P\)\s+in\s+(\d+)\s+cluster"
)
RE_HV_VMID = re.compile(r"HV\s+WIN\s+VMID:\s+guest\s+Stage-2\s+VMID=(\d+)\s+active")
RE_HV_MSI = re.compile(r"HV\s+WIN\s+MSI:\s+(.*)")
RE_HV_PCIE = re.compile(r"HV\s+WIN\s+PCIE:\s+(.*)")
RE_HV_XHCI = re.compile(r"HV\s+WIN\s+XHCI:\s+(.*)")
RE_HV_FAIL = re.compile(r"HV\s+WIN\s+(?:PSCI|VMID|MSI|PCIE|XHCI|vGIC):.*(?:failed|not found|ERROR)", re.IGNORECASE)
RE_SPTM = re.compile(r"SPTM_EMULATION|SPTM emulation", re.IGNORECASE)

FAULT_PATTERNS = (
    "*** STOP:",
    "BUGCHECK",
    "HAL_INITIALIZATION_FAILED",
    "CRITICAL_PROCESS_DIED",
    "Unhandled exception",
    "Synchronous Exception at",
    "UNEXPECTED EXCEPTION",
    "ASSERT [",
    "PANIC:",
    "Fatal error",
    "ESR_EL",
)


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


def judge_uart_log(
    log_path: str | Path,
    *,
    soc: str | None = None,
) -> dict[str, Any]:
    """Parse a captured hardware UART log and return a structured verdict."""
    safe_log = assert_safe_file_path(log_path, "UART log")
    if not safe_log.is_file():
        raise TetherError(f"UART log not found: {safe_log}")

    raw_text = safe_log.read_text(encoding="utf-8", errors="replace")
    clean = strip_ansi(raw_text)
    lines = clean.splitlines()

    expect_cpus: int | None = None
    expect_clusters: int | None = None
    expect_pa_bits: int | None = None
    if soc:
        spec = load_soc_spec(soc)
        expect_cpus = int(spec["cpus"])
        expect_clusters = int(spec["clusters"])
        expect_pa_bits = int(spec["pa_bits"])

    acpi: dict[str, Any] = {"installed": False, "errors": []}
    smbios: dict[str, Any] = {"installed": False}
    vgic: dict[str, Any] = {
        "ran": False,
        "result": None,
        "pass": 0,
        "fail": 0,
        "gap": 0,
        "skip": 0,
        "cores": None,
        "dist": None,
        "redist": None,
        "failed_checks": [],
        "gaps": [],
    }
    ramdisk: dict[str, Any] = {"registered": False, "errors": []}
    windows: dict[str, Any] = {"loading_files": False}
    hv_win: dict[str, Any] = {
        "vgic": None,
        "psci": None,
        "vmid": None,
        "msi_lines": 0,
        "pcie_lines": 0,
        "xhci_lines": 0,
        "sptm_emulation_seen": False,
        "errors": [],
    }
    faults: list[str] = []

    for line in lines:
        s = line.strip()
        if not s:
            continue

        # [ASIWIN-ACPI]
        m = RE_ACPI_SUMMARY.search(s)
        if m:
            acpi["installed"] = True
            acpi["profile"] = m.group(1)
            acpi["cpus"] = int(m.group(2))
            acpi["clusters"] = int(m.group(3))
            acpi["gicd"] = m.group(4)
            acpi["gicr"] = m.group(5)
        elif "[ASIWIN-ACPI]" in s:
            em = RE_ACPI_ERROR.search(s)
            if em:
                acpi["errors"].append(em.group(1).strip())
            elif "installed (" in s:
                acpi["installed"] = True

        # [ASIWIN-SMBIOS]
        m = RE_SMBIOS.search(s)
        if m:
            smbios["installed"] = True
            smbios["product"] = m.group(1)
            smbios["board"] = m.group(2)

        # [VGIC-SELFTEST]
        if "[VGIC-SELFTEST]" in s or s.startswith("vgic:"):
            vgic["ran"] = True
        m = RE_VGIC_PASS.search(s)
        if m:
            vgic["result"] = "PASS"
            vgic["pass"] = int(m.group(1))
            vgic["gap"] = int(m.group(2))
            vgic["cores"] = int(m.group(3))
            vgic["dist"] = m.group(4)
            vgic["redist"] = m.group(5)
        m = RE_VGIC_FAIL.search(s)
        if m:
            vgic["result"] = "FAIL"
            vgic["fail"] = max(vgic["fail"], 1)
            vgic["fail_detail"] = m.group(1).strip()
        m = RE_VGIC_SUMMARY.search(s)
        if m:
            vgic["pass"] = int(m.group(1))
            vgic["fail"] = int(m.group(2))
            vgic["gap"] = int(m.group(3))
            vgic["skip"] = int(m.group(4))
            vgic["cores"] = int(m.group(5))
        m = RE_VGIC_CHECK.search(s)
        if m:
            kind = m.group(1).strip()
            entry = {"name": m.group(2).strip(), "detail": m.group(3).strip()}
            if kind == "FAIL":
                vgic["failed_checks"].append(entry)
            elif kind == "GAP":
                vgic["gaps"].append(entry)

        # [ASIWIN-RAMDISK]
        m = RE_RAMDISK_REG.search(s)
        if m:
            ramdisk["registered"] = m.group(3).lower() == "success"
            ramdisk["base"] = m.group(1)
            ramdisk["bytes"] = int(m.group(2))
            ramdisk["status"] = m.group(3)
        m = RE_RAMDISK_ERR.search(s)
        if m:
            ramdisk["errors"].append(m.group(1).strip())

        # Windows Boot Manager
        if RE_LOADING_FILES.search(s):
            windows["loading_files"] = True

        # hv_win diagnostics
        m = RE_HV_VGIC.search(s)
        if m:
            hv_win["vgic"] = {
                "cpus": int(m.group(1)),
                "pa_bits": int(m.group(2)),
                "gicd": m.group(3),
                "gicr": m.group(4),
            }
        m = RE_HV_PSCI.search(s)
        if m:
            hv_win["psci"] = {
                "chip_id": m.group(1),
                "cpus": int(m.group(2)),
                "e_cores": int(m.group(3)),
                "p_cores": int(m.group(4)),
                "clusters": int(m.group(5)),
            }
        m = RE_HV_VMID.search(s)
        if m:
            hv_win["vmid"] = int(m.group(1))
        if RE_HV_MSI.search(s):
            hv_win["msi_lines"] += 1
        if RE_HV_PCIE.search(s):
            hv_win["pcie_lines"] += 1
        if RE_HV_XHCI.search(s):
            hv_win["xhci_lines"] += 1
        if RE_SPTM.search(s):
            hv_win["sptm_emulation_seen"] = True
        if RE_HV_FAIL.search(s):
            hv_win["errors"].append(s)

        # Fatal crashes / faults (ignore benign text inside vgic self-test descriptions)
        if not s.startswith("vgic:") and any(pat in s for pat in FAULT_PATTERNS):
            if len(faults) < 16 and s not in faults:
                faults.append(s)

    failures: list[str] = []
    warnings: list[str] = []
    missing: list[str] = []

    if acpi["errors"]:
        failures.extend(f"ACPI error: {e}" for e in acpi["errors"])
    if not acpi["installed"]:
        missing.append("[ASIWIN-ACPI] tables not observed")

    if not smbios["installed"]:
        missing.append("[ASIWIN-SMBIOS] SMBIOS 3.0 marker not observed")

    if not vgic["ran"]:
        missing.append("[VGIC-SELFTEST] did not run")
    elif vgic["result"] == "FAIL" or vgic["fail"] > 0 or vgic["failed_checks"]:
        failures.append(
            f"[VGIC-SELFTEST] FAILED (pass={vgic['pass']}, fail={vgic['fail']}, gap={vgic['gap']})"
        )
    elif vgic["result"] != "PASS":
        missing.append("[VGIC-SELFTEST] started but no PASS/FAIL summary line found")

    if ramdisk["errors"]:
        failures.extend(f"RAM disk error: {e}" for e in ramdisk["errors"])

    if hv_win["errors"]:
        failures.extend(f"hv_win error: {e}" for e in hv_win["errors"])

    # SoC-specific cross-checks when --soc is provided
    if expect_cpus is not None:
        if acpi.get("cpus") is not None and acpi["cpus"] != expect_cpus:
            failures.append(f"ACPI CPU count {acpi['cpus']} != expected {expect_cpus} ({soc})")
        if vgic.get("cores") is not None and vgic["cores"] != expect_cpus:
            failures.append(f"vGIC self-test cores {vgic['cores']} != expected {expect_cpus} ({soc})")
        if hv_win["vgic"] and hv_win["vgic"]["cpus"] != expect_cpus:
            failures.append(
                f"hv_win vGIC CPUs {hv_win['vgic']['cpus']} != expected {expect_cpus} ({soc})"
            )
    if expect_clusters is not None:
        if acpi.get("clusters") is not None and acpi["clusters"] != expect_clusters:
            failures.append(
                f"ACPI cluster count {acpi['clusters']} != expected {expect_clusters} ({soc})"
            )
        if hv_win["psci"] and hv_win["psci"]["clusters"] != expect_clusters:
            failures.append(
                f"hv_win PSCI clusters {hv_win['psci']['clusters']} != expected {expect_clusters} ({soc})"
            )
    if expect_pa_bits is not None and hv_win["vgic"]:
        if hv_win["vgic"]["pa_bits"] < expect_pa_bits:
            failures.append(
                f"hv_win vGIC PA bits {hv_win['vgic']['pa_bits']} < expected {expect_pa_bits} ({soc})"
            )

    if faults:
        failures.append(f"fault/crash detected in UART log: {faults[0]}")

    if vgic["gap"] > 0:
        warnings.append(f"vGIC self-test reported {vgic['gap']} architectural gap(s)")

    # Determine overall verdict
    if failures:
        verdict = "FAIL"
    elif not lines:
        verdict = "INCOMPLETE"
        missing.append("UART log is empty")
    elif missing:
        verdict = "INCOMPLETE"
    elif vgic["gap"] > 0:
        verdict = "PASS-WITH-GAPS"
    else:
        verdict = "PASS"

    stages = {
        "hv_win": bool(hv_win["vgic"] or hv_win["psci"] or hv_win["vmid"]),
        "uefi_acpi": bool(acpi["installed"]),
        "uefi_smbios": bool(smbios["installed"]),
        "vgic_selftest_pass": vgic["result"] == "PASS" and vgic["fail"] == 0,
        "ramdisk_registered": bool(ramdisk["registered"]),
        "windows_loading_files": bool(windows["loading_files"]),
    }

    return {
        "schema": "asiwin.verdict/1",
        "ok": verdict in ("PASS", "PASS-WITH-GAPS"),
        "verdict": verdict,
        "soc": soc or "unspecified",
        "log_path": str(safe_log),
        "line_count": len(lines),
        "byte_count": safe_log.stat().st_size,
        "stages": stages,
        "acpi": acpi,
        "smbios": smbios,
        "vgic_selftest": vgic,
        "ramdisk": ramdisk,
        "windows": windows,
        "hv_win": hv_win,
        "faults": faults,
        "failures": failures,
        "missing": missing,
        "warnings": warnings,
    }


def format_verdict(report: dict[str, Any]) -> str:
    lines = [
        f"=== ASIWIN Hardware Session Verdict: {report['verdict']} ===",
        f"  Log      : {report['log_path']} ({report['line_count']} lines, {report['byte_count']} bytes)",
        f"  SoC      : {report['soc']}",
        f"  Stages   : " + ", ".join(f"{k}={'YES' if v else 'no'}" for k, v in report["stages"].items()),
    ]
    v = report["vgic_selftest"]
    if v["ran"]:
        lines.append(
            f"  vGIC     : {v['result'] or 'NO-RESULT'} (pass={v['pass']} fail={v['fail']} gap={v['gap']} skip={v['skip']} cores={v['cores']})"
        )
    if report["hv_win"]["vgic"]:
        hv = report["hv_win"]["vgic"]
        lines.append(
            f"  hv_win   : {hv['cpus']} CPUs, {hv['pa_bits']}-bit PA, GICD={hv['gicd']} GICR={hv['gicr']} "
            f"VMID={report['hv_win']['vmid']} SPTM={report['hv_win']['sptm_emulation_seen']}"
        )
    if report["windows"]["loading_files"]:
        lines.append("  Windows  : bootmgfw.efi reached 'Loading files...'")
    for w in report["warnings"]:
        lines.append(f"  WARN     : {w}")
    for m in report["missing"]:
        lines.append(f"  MISSING  : {m}")
    for f in report["failures"]:
        lines.append(f"  FAIL     : {f}")
    return "\n".join(lines)


def _safe_slug(label: str) -> str:
    slug = re.sub(r"[^a-z0-9._-]+", "-", label.strip().lower())
    slug = slug.strip(".-")[:48].strip(".-")
    return slug or "hw-probe"


def _redacted_host_facts() -> dict[str, str]:
    def run_quiet(argv: list[str]) -> str:
        try:
            r = subprocess.run(argv, capture_output=True, text=True, timeout=5, check=False)
            return r.stdout.strip() if r.returncode == 0 else ""
        except (OSError, subprocess.TimeoutExpired):
            return ""

    return {
        "model": run_quiet(["sysctl", "-n", "hw.model"]),
        "cpu": run_quiet(["sysctl", "-n", "machdep.cpu.brand_string"]),
        "macos": platform.mac_ver()[0],
        "macos_build": run_quiet(["sw_vers", "-buildVersion"]),
        "arch": platform.machine(),
        "python": platform.python_version(),
    }


def write_evidence_bundle(
    log_path: str | Path,
    report: dict[str, Any],
    *,
    out_root: str | Path = HW_PROBES_DIR,
    label: str = "hw-probe",
) -> dict[str, Any]:
    """Write a tamper-evident SHA-256 hardware probe evidence bundle."""
    safe_log = assert_safe_file_path(log_path, "UART log")
    safe_root = assert_safe_file_path(out_root, "evidence bundle root")
    safe_root.mkdir(parents=True, exist_ok=True)

    now = dt.datetime.now(dt.timezone.utc)
    bundle_dir = safe_root / f"{now:%Y%m%dT%H%M%SZ}-{_safe_slug(label)}"
    if bundle_dir.exists():
        # Append microseconds if invoked twice within the same second
        bundle_dir = safe_root / f"{now:%Y%m%dT%H%M%S_%fZ}-{_safe_slug(label)}"
    if bundle_dir.exists():
        raise TetherError(f"refusing to overwrite existing evidence bundle: {bundle_dir}")

    staging = Path(tempfile.mkdtemp(prefix=".asiwin-probe-", dir=str(safe_root)))
    try:
        shutil.copyfile(safe_log, staging / "capture.log")
        (staging / "verdict.json").write_text(
            json.dumps(report, indent=2, sort_keys=False) + "\n", encoding="utf-8"
        )
        (staging / "verdict.txt").write_text(format_verdict(report) + "\n", encoding="utf-8")
        host_facts = _redacted_host_facts()
        (staging / "host_machine.json").write_text(
            json.dumps(host_facts, indent=2) + "\n", encoding="utf-8"
        )

        file_hashes: dict[str, str] = {}
        for fname in BUNDLE_FILES:
            if fname == "MANIFEST.json":
                continue
            digest, _ = sha256_file(staging / fname)
            file_hashes[fname] = digest

        manifest = {
            "format": BUNDLE_FORMAT,
            "created_utc": now.isoformat(timespec="seconds"),
            "label": label,
            "soc": report.get("soc", "unspecified"),
            "verdict": report["verdict"],
            "ok": report["ok"],
            "ram_only_enforced": True,
            "files": file_hashes,
        }
        (staging / "MANIFEST.json").write_text(
            json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
        )
        staging.rename(bundle_dir)
    except Exception:
        shutil.rmtree(staging, ignore_errors=True)
        raise

    return {
        "bundle_dir": str(bundle_dir),
        "manifest": manifest,
    }


def verify_evidence_bundle(bundle_dir: str | Path) -> dict[str, Any]:
    """Re-hash every file in a probe bundle and re-judge capture.log to detect tampering."""
    base = assert_safe_file_path(bundle_dir, "bundle directory")
    manifest_path = base / "MANIFEST.json"
    if not manifest_path.is_file():
        raise TetherError(f"missing MANIFEST.json in {base}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("format") != BUNDLE_FORMAT:
        raise TetherError(f"unexpected bundle format {manifest.get('format')!r}")

    problems: list[str] = []
    for fname in BUNDLE_FILES:
        if not (base / fname).is_file():
            problems.append(f"missing {fname}")

    recorded_files = manifest.get("files") or {}
    for fname, want_sha in recorded_files.items():
        fpath = base / fname
        if not fpath.is_file():
            problems.append(f"missing recorded file {fname}")
            continue
        actual_sha, _ = sha256_file(fpath)
        if actual_sha != want_sha:
            problems.append(f"SHA-256 mismatch for {fname}: got {actual_sha}, expected {want_sha}")

    # Re-judge capture.log and compare against stored verdict
    cap = base / "capture.log"
    if cap.is_file():
        soc_arg = manifest.get("soc")
        if soc_arg == "unspecified":
            soc_arg = None
        rejudged = judge_uart_log(cap, soc=soc_arg)
        if rejudged["verdict"] != manifest.get("verdict"):
            problems.append(
                f"re-judged verdict {rejudged['verdict']} != manifest verdict {manifest.get('verdict')}"
            )

    return {
        "ok": not problems,
        "bundle_dir": str(base),
        "verdict": manifest.get("verdict"),
        "problems": problems,
    }


# ---------------------------------------------------------------------------
# Subcommand 4: tether (RAM-only proxy dry-run / safe live connector)
# ---------------------------------------------------------------------------

def run_tether_dry_run(plan: dict[str, Any], serial_device: str | None = None) -> list[str]:
    """Return the exact RAM-only m1n1 proxy call sequence without touching any device."""
    assert_no_m1n1_setup()
    if serial_device:
        assert_safe_serial_device(serial_device)

    steps = [
        "1. Verify NO m1n1.setup / PMU module imported (SPMI PMU untouched)",
        f"2. Open USB-C m1n1 proxy via m1n1.proxy.UartInterface (device={serial_device or 'DRY-RUN'})",
        "3. Handshake: bootstrap_port(iface, p) + ProxyUtils(p) (RAM heap only)",
        f"4. Verify chip_id == {plan['target']['chip_id']} and SPTM mode == {plan['target']['sptm_mode']}",
    ]
    for idx, r in enumerate(plan["regions"], start=5):
        steps.append(
            f"{idx}. RAM-only stage {r['name']} @ {r['base']}..{r['end']} ({r['size_mib']:.2f} MiB, align={r['alignment']})"
        )
    if plan.get("ramdisk_trailer"):
        tr = plan["ramdisk_trailer"]
        steps.append(
            f"   -> Write 4 KiB WRAMDSK1 trailer LAST @ {tr['trailer_phys_addr']} (CRC32={tr['crc32']})"
        )
    steps.extend([
        "N-2. Cache maintenance: dc_cvau + ic_ivau over staged RAM blocks",
        f"N-1. kboot_set_chosen('bootargs', '{plan['bootargs']}') + kboot_prepare_dt(fdt)",
        "N.   Handover to hypervisor/UEFI in RAM (ZERO disk, NVRAM, or PMU writes)",
    ])
    return steps


# ---------------------------------------------------------------------------
# CLI Entry Point
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="asiwin_tether.py",
        description="RAM-only hardware bring-up kit for M4 Max (T6041), M4 Pro (T6040), M4 Air 15\" (T8132 / Mac16,13) & M2 Air (T8112).",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    soc_choices = ("t6041", "t6040", "t8132", "t8112")

    p_pre = sub.add_parser("preflight", help="Validate artifacts, SHA-256s, deps, and USB-C ports")
    p_pre.add_argument("--soc", choices=(*soc_choices, "all"), default="all")
    p_pre.add_argument("--require-usb", action="store_true", help="Fail if no USB-C serial device is attached")
    p_pre.add_argument("--json", action="store_true", help="Emit JSON output")

    p_plan = sub.add_parser("plan", help="Generate & validate 32 MiB-aligned RAM-only load plan")
    p_plan.add_argument("--soc", choices=soc_choices, required=True)
    p_plan.add_argument("--mode", choices=("selftest", "winram", "trace"), default="selftest")
    p_plan.add_argument("--dram-gb", type=int, default=None, help="Override DRAM size in GiB")
    p_plan.add_argument("--uefi", type=Path, default=None, help="Override UEFI .fd path")
    p_plan.add_argument("--m1n1", type=Path, default=None, help="Override m1n1.macho path")
    p_plan.add_argument("--winram", type=Path, default=None, help="Override winram.img path")
    p_plan.add_argument("--out", type=Path, default=None, help="Write deterministic JSON load plan to file")
    p_plan.add_argument("--write-trailer", type=Path, default=None, help="Write 4 KiB WRAMDSK1 trailer binary (winram mode)")
    p_plan.add_argument("--json", action="store_true", help="Print full JSON plan to stdout")

    p_verd = sub.add_parser("verdict", help="Judge UART log and write tamper-evident SHA-256 bundle")
    p_verd.add_argument("--log", required=True, help="Path to captured UART log file")
    p_verd.add_argument("--soc", choices=soc_choices, default=None)
    p_verd.add_argument("--label", default="hw-probe", help="Short label for evidence bundle directory")
    p_verd.add_argument("--out-dir", type=Path, default=HW_PROBES_DIR, help="Output root for evidence bundles")
    p_verd.add_argument("--no-bundle", action="store_true", help="Judge only; do not write evidence bundle")
    p_verd.add_argument("--json", action="store_true", help="Emit JSON output")

    p_vb = sub.add_parser("verify-bundle", help="Re-hash and re-judge an evidence bundle")
    p_vb.add_argument("--dir", required=True, help="Path to evidence bundle directory")
    p_vb.add_argument("--json", action="store_true")

    p_teth = sub.add_parser("tether", help="RAM-only proxy dry-run sequence generator")
    p_teth.add_argument("--soc", choices=soc_choices, required=True)
    p_teth.add_argument("--mode", choices=("selftest", "winram", "trace"), default="selftest")
    p_teth.add_argument("--serial-device", default=None, help="USB-C /dev/cu.usbmodem* port")
    p_teth.add_argument("--dry-run", action="store_true", default=True)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        assert_no_m1n1_setup()

        if args.command == "preflight":
            report = run_preflight(soc=args.soc, require_usb=args.require_usb)
            if args.json:
                print(json.dumps(report, indent=2))
            else:
                print(format_preflight(report))
            return 0 if report["ok"] else 2

        if args.command == "plan":
            plan = build_load_plan(
                args.soc,
                mode=args.mode,
                dram_gb=args.dram_gb,
                uefi_path=args.uefi,
                m1n1_path=args.m1n1,
                winram_path=args.winram,
            )
            if args.out is not None:
                out_path = assert_safe_file_path(args.out, "plan output")
                out_path.parent.mkdir(parents=True, exist_ok=True)
                out_path.write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
            if args.write_trailer is not None:
                if args.mode != "winram" or not plan.get("ramdisk_trailer"):
                    raise TetherError("--write-trailer requires --mode winram")
                tr_path = assert_safe_file_path(args.write_trailer, "WRAMDSK1 trailer output")
                tr_info = plan["ramdisk_trailer"]
                trailer = build_wramdsk1_trailer(
                    int(tr_info["image_bytes"]),
                    int(tr_info["crc32_int"]),
                    str(tr_info["sha256"]),
                )
                tr_path.parent.mkdir(parents=True, exist_ok=True)
                tr_path.write_bytes(trailer)
            if args.json:
                print(json.dumps(plan, indent=2))
            else:
                print(format_plan(plan))
            return 0

        if args.command == "verdict":
            report = judge_uart_log(args.log, soc=args.soc)
            bundle_info = None
            if not args.no_bundle:
                bundle_info = write_evidence_bundle(
                    args.log,
                    report,
                    out_root=args.out_dir,
                    label=args.label,
                )
            payload = {"verdict_report": report, "bundle": bundle_info}
            if args.json:
                print(json.dumps(payload, indent=2))
            else:
                print(format_verdict(report))
                if bundle_info:
                    print(f"  Evidence : {bundle_info['bundle_dir']}")
            return 0 if report["ok"] else (1 if report["verdict"] == "FAIL" else 2)

        if args.command == "verify-bundle":
            res = verify_evidence_bundle(args.dir)
            print(json.dumps(res, indent=2))
            return 0 if res["ok"] else 1

        if args.command == "tether":
            plan = build_load_plan(args.soc, mode=args.mode)
            steps = run_tether_dry_run(plan, serial_device=args.serial_device)
            print(format_plan(plan))
            print("\nRAM-Only Tether Sequence (DRY-RUN):")
            for step in steps:
                print(f"  {step}")
            return 0

        return 2
    except (SafetyError, TetherError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())

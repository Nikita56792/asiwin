#!/usr/bin/env python3
"""
Safe Read-Only Local Apple macOS Firmware Extractor & Cataloger.

Read-only scans local macOS `/usr/share/firmware/wifi/`, `/usr/share/firmware/bluetooth/`,
`/usr/share/firmware/isp/`, `/usr/standalone/firmware/`, and `/System/Library/Firmware/`
(if present) on this Apple Silicon Mac (`Mac16,5` / M4 Max or M1/M2/M3) to catalog and
extract local Broadcom Wi-Fi & Bluetooth firmware, CLM (`.clmb`), TxCap (`.txcb`),
NVRAM (`.txt`), BT patchram/PTB blobs, and optional Apple ISP Camera & AGX GPU firmware /
calibration metadata strictly into:
    `/Volumes/w11-dev/images/firmware-pack/`

NEVER writes Apple binaries into the git repository (`/Users/nikitasyzdykov/Desktop/w11/`).
Produces `/Volumes/w11-dev/images/firmware-pack/firmware_manifest.json` with SHA-256
hashes, `<FW-TAG>`/FWID verification against the active macOS Wi-Fi firmware, graceful
`not_present_on_host` records when macOS SIP/Preboot sealing hides raw ISP/AGX blobs, and
explicit target driver mappings for `AppleWlanBt.sys`, `AppleCamera.sys`, and `AppleAgx.sys`.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
from pathlib import Path
from typing import Any

W11_ROOT = Path(os.environ.get("W11_ROOT", "/Users/nikitasyzdykov/Desktop/w11")).resolve()
W11_DEV = Path(os.environ.get("W11_DEV", "/Volumes/w11-dev")).resolve()
DEFAULT_OUT_DIR = W11_DEV / "images" / "firmware-pack"

MACOS_WIFI_FW_DIR = Path("/usr/share/firmware/wifi")
MACOS_BT_FW_DIR = Path("/usr/share/firmware/bluetooth")
MACOS_ISP_SHARE_FW_DIR = Path("/usr/share/firmware/isp")
MACOS_STANDALONE_FW_DIR = Path("/usr/standalone/firmware")
MACOS_SYS_FW_DIR = Path("/System/Library/Firmware")

# Non-camera / non-GPU vendor firmware trees under /usr/standalone/firmware/
# (e.g. MCDP29XX/isp is MegaChips DisplayPort converter ISP, NOT Apple Camera ISP).
STANDALONE_EXCLUDED_TOP_DIRS = {
    "mcdp29xx",
    "dp865",
    "pfx",
    "s4e",
    "slam",
    "nfrestore",
    "fud",
    "t302",
    "t303",
    "ibridge1_1customer.bundle",
}

ISP_CANDIDATE_EXTENSIONS = {".bin", ".im4p", ".setfile", ".plist", ".fw", ".dat", ".cal", ".json", ".raw"}
AGX_CANDIDATE_EXTENSIONS = {".bin", ".im4p", ".fw", ".plist", ".json", ".elf", ".macho"}

SKU_SUFFIXES = ("-ID", "-X0", "-X2", "-X3")
BRCM_TRX_MAGIC = 0x30524448  # "HDR0" little-endian


FORBIDDEN_OUTPUT_PREFIXES = (
    Path("/System"),
    Path("/Preboot"),
    Path("/Volumes/Preboot"),
    Path("/usr"),
    Path("/bin"),
    Path("/sbin"),
    Path("/etc"),
    Path("/Library"),
    Path("/dev"),
)

FORBIDDEN_EXACT_OUTPUTS = (
    Path("/"),
    Path("/Volumes"),
    Path("/private"),
    Path("/var"),
)


def assert_safe_output_dir(out_dir: Path) -> None:
    """Hard guard: NEVER allow extraction into the git repo, macOS system/Preboot trees, /dev, or volume roots."""
    if out_dir.is_symlink():
        raise RuntimeError(f"REFUSED: output directory '{out_dir}' is a symlink.")
    resolved = out_dir.resolve()
    try:
        resolved.relative_to(W11_ROOT)
        raise RuntimeError(
            f"REFUSED: output directory '{resolved}' is inside git repo '{W11_ROOT}'. "
            "Apple firmware blobs must remain strictly local under /Volumes/w11-dev/images/firmware-pack/."
        )
    except ValueError:
        pass

    if resolved in FORBIDDEN_EXACT_OUTPUTS or resolved == W11_DEV or resolved == Path.home().resolve():
        raise RuntimeError(f"REFUSED: unsafe output directory root '{resolved}'.")

    for forbidden in FORBIDDEN_OUTPUT_PREFIXES:
        try:
            resolved.relative_to(forbidden)
            raise RuntimeError(
                f"REFUSED: output directory '{resolved}' is inside protected system path '{forbidden}'."
            )
        except ValueError:
            pass
        # Also catch macOS firmlinked /private/etc, /private/var/db, etc.
        try:
            resolved.relative_to(forbidden.resolve())
            raise RuntimeError(
                f"REFUSED: output directory '{resolved}' resolves inside protected system path '{forbidden}'."
            )
        except ValueError:
            pass


def sanitize_path_token(raw: str) -> str:
    """Ensure hardware-probed tokens (e.g. module-instance) can never inject path traversal."""
    cleaned = raw.strip()
    if not cleaned or "/" in cleaned or "\\" in cleaned or ".." in cleaned or "\x00" in cleaned:
        return ""
    if not re.fullmatch(r"[A-Za-z0-9._-]+", cleaned):
        return ""
    return cleaned


def run_readonly_cmd(cmd: list[str], timeout: int = 15) -> str:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=False)
        return proc.stdout if proc.returncode == 0 else ""
    except Exception:
        return ""


def parse_le_hex_bytes(hex_str: str) -> int | None:
    hex_str = hex_str.strip()
    if not hex_str or len(hex_str) % 2 != 0:
        return None
    try:
        raw = bytes.fromhex(hex_str)
        return int.from_bytes(raw, "little")
    except ValueError:
        return None


def probe_host_hardware() -> dict[str, Any]:
    """Read-only probe of local Apple Silicon Mac model, SoC, WLAN, and Bluetooth DT properties."""
    hw_model = run_readonly_cmd(["sysctl", "-n", "hw.model"]).strip() or "unknown"

    dt_root = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-d", "2", "-l"])
    board_compat = ""
    soc_compat = ""
    m_board = re.search(r'"compatible"\s*=\s*<"([^"]+)"', dt_root)
    if m_board:
        board_compat = m_board.group(1)
    dt_armio = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "arm-io", "-d", "1", "-l"])
    m_soc = re.search(r'"compatible"\s*=\s*<"(arm-io,[^"]+)"', dt_armio)
    if m_soc:
        soc_compat = m_soc.group(1)

    wlan_dt = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "wlan", "-l"])
    wlan_compat = re.findall(r'"compatible"\s*=\s*<([^>]+)>', wlan_dt)
    wlan_compat_list: list[str] = []
    for entry in wlan_compat:
        for tok in re.findall(r'"([^"]+)"', entry):
            if tok not in wlan_compat_list:
                wlan_compat_list.append(tok)

    def grab_hex_prop(blob: str, key: str) -> int | None:
        m = re.search(rf'"{re.escape(key)}"\s*=\s*<([0-9a-fA-F]+)>', blob)
        return parse_le_hex_bytes(m.group(1)) if m else None

    vendor_id = grab_hex_prop(wlan_dt, "vendor-id")
    device_id = grab_hex_prop(wlan_dt, "device-id")
    subsys_vendor_id = grab_hex_prop(wlan_dt, "subsystem-vendor-id")
    subsys_id = grab_hex_prop(wlan_dt, "subsystem-id")
    revision_id = grab_hex_prop(wlan_dt, "revision-id")

    m_mod = re.search(r'"module-instance"\s*=\s*<"([^"]+)">', wlan_dt)
    module_instance = sanitize_path_token(m_mod.group(1)) if m_mod else ""

    antenna_sku = ""
    m_sku = re.search(r'"wifi-antenna-sku-info"\s*=\s*<([0-9a-fA-F]+)>', wlan_dt)
    if m_sku:
        try:
            raw_sku = bytes.fromhex(m_sku.group(1))
            ascii_matches = re.findall(rb"[A-Z][0-9A-Z]", raw_sku)
            if ascii_matches:
                antenna_sku = ascii_matches[0].decode("ascii")
        except ValueError:
            antenna_sku = ""

    bt_dt = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "bluetooth", "-l"])
    bt_compat = ""
    m_bt_c = re.search(r'"compatible"\s*=\s*<"([^"]+)"', bt_dt)
    if m_bt_c:
        bt_compat = m_bt_c.group(1)
    bt_vendor = grab_hex_prop(bt_dt, "vendor-id")
    bt_product = grab_hex_prop(bt_dt, "product-id")

    airport = run_readonly_cmd(["system_profiler", "SPAirPortDataType"], timeout=20)
    active_fw_line = ""
    active_fwid = ""
    m_fw = re.search(r"Firmware Version:\s*(.+)", airport)
    if m_fw:
        active_fw_line = m_fw.group(1).strip()
        m_id = re.search(r"FWID\s+([0-9a-fA-F-]+)", active_fw_line)
        if m_id:
            active_fwid = m_id.group(1).lower()

    # Determine active Broadcom chip family from PCI subsystem / device ID
    active_chip_family = "4387"
    if subsys_id == 0x4388 or device_id == 0x4434:
        active_chip_family = "4388"
    elif subsys_id == 0x4387 or device_id == 0x4433:
        active_chip_family = "4387"
    elif subsys_id == 0x4378 or device_id == 0x4425:
        active_chip_family = "4378"

    # Read-only Apple ISP Camera & AGX GPU IODeviceTree discovery (never fails if absent)
    isp_node = "isp0"
    isp_dt = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "isp0", "-d", "1", "-l"])
    if not isp_dt.strip():
        isp_node = "isp"
        isp_dt = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "isp", "-d", "1", "-l"])
    isp_compat_list: list[str] = []
    for entry in re.findall(r'"compatible"\s*=\s*<([^>]+)>', isp_dt):
        for tok in re.findall(r'"([^"]+)"', entry):
            if tok not in isp_compat_list:
                isp_compat_list.append(tok)
    m_isp_uuid = re.search(r'"uuid"\s*=\s*<"([^"]+)">', isp_dt)
    m_isp_segs = re.search(r'"segment-names"\s*=\s*<"([^"]+)">', isp_dt)
    isp_preloaded = grab_hex_prop(isp_dt, "pre-loaded")
    isp_sensor_type = grab_hex_prop(isp_dt, "sensor-type")
    isp_camera_front = grab_hex_prop(isp_dt, "camera-front")

    gfx_asc_dt = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "gfx-asc", "-d", "1", "-l"])
    sgx_dt = run_readonly_cmd(["ioreg", "-p", "IODeviceTree", "-r", "-n", "sgx", "-d", "1", "-l"])
    m_agx_compat = re.search(r'"compatible"\s*=\s*<"([^"]+)">', gfx_asc_dt)
    m_agx_role = re.search(r'"role"\s*=\s*<"([^"]+)">', gfx_asc_dt)
    m_agx_segs = re.search(r'"segment-names"\s*=\s*<"([^"]+)">', gfx_asc_dt)
    agx_iop_ver = grab_hex_prop(gfx_asc_dt, "iop-version")
    sgx_metal_std = grab_hex_prop(sgx_dt, "metal-standard")
    sgx_has_kf = grab_hex_prop(sgx_dt, "has-kf")

    return {
        "hw_model": hw_model,
        "board_compatible": board_compat,
        "soc_compatible": soc_compat,
        "wlan": {
            "pci_vendor_id": f"0x{vendor_id:04x}" if vendor_id is not None else None,
            "pci_device_id": f"0x{device_id:04x}" if device_id is not None else None,
            "pci_subsystem_vendor_id": f"0x{subsys_vendor_id:04x}" if subsys_vendor_id is not None else None,
            "pci_subsystem_id": f"0x{subsys_id:04x}" if subsys_id is not None else None,
            "pci_revision_id": f"0x{revision_id:02x}" if revision_id is not None else None,
            "dt_compatible": wlan_compat_list,
            "active_chip_family": f"BCM{active_chip_family}",
            "module_instance": module_instance,
            "antenna_sku": antenna_sku,
            "active_macos_fw_version": active_fw_line,
            "active_macos_fwid": active_fwid,
        },
        "bluetooth": {
            "dt_compatible": bt_compat,
            "vendor_id": f"0x{bt_vendor:04x}" if bt_vendor is not None else None,
            "product_id": f"0x{bt_product:04x}" if bt_product is not None else None,
        },
        "isp": {
            "dt_node": isp_node if isp_dt.strip() else None,
            "dt_compatible": isp_compat_list,
            "uuid": m_isp_uuid.group(1) if m_isp_uuid else None,
            "pre_loaded_by_iboot": bool(isp_preloaded) if isp_preloaded is not None else None,
            "sensor_type": isp_sensor_type,
            "camera_front": bool(isp_camera_front) if isp_camera_front is not None else None,
            "segment_names": m_isp_segs.group(1).split(";") if m_isp_segs else [],
        },
        "agx": {
            "asc_node": "gfx-asc" if gfx_asc_dt.strip() else None,
            "asc_compatible": m_agx_compat.group(1) if m_agx_compat else None,
            "role": m_agx_role.group(1) if m_agx_role else None,
            "iop_version": agx_iop_ver,
            "segment_names": m_agx_segs.group(1).split(";") if m_agx_segs else [],
            "sgx_present": bool(sgx_dt.strip()),
            "sgx_metal_standard": f"0x{sgx_metal_std:08x}" if sgx_metal_std is not None else None,
            "sgx_has_kf": bool(sgx_has_kf) if sgx_has_kf is not None else None,
        },
    }


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def inspect_trx_blob(path: Path) -> dict[str, Any]:
    data = path.read_bytes()
    magic = struct.unpack_from("<I", data, 0)[0] if len(data) >= 4 else 0
    has_trx_hdr = magic == BRCM_TRX_MAGIC
    fw_tag = ""
    fwid = ""
    m = re.search(rb"<FW-TAG>([^\x00\r\n]+)", data)
    if m:
        fw_tag = m.group(1).decode("ascii", errors="replace").strip()
        m_id = re.search(r"FWID=([0-9a-fA-F-]+)", fw_tag)
        if m_id:
            fwid = m_id.group(1).lower()
    return {
        "has_trx_hdr0": has_trx_hdr,
        "first_word": f"0x{magic:08x}",
        "fw_tag": fw_tag,
        "fwid": fwid,
    }


def classify_wifi_role(filename: str) -> tuple[str, str]:
    """Return (role, driver_loader_stage) for a Wi-Fi firmware file."""
    lower = filename.lower()
    if lower.endswith(".trx"):
        return "wifi_trx", "brcm_fw_loader:TRX_TCM_UPLOAD"
    if lower.endswith(".clmb"):
        return "wifi_clm", "brcm_fw_loader:BRCM_DLOAD_TYPE_CLM"
    if lower.endswith(".txcb"):
        return "wifi_txcap", "brcm_fw_loader:BRCM_DLOAD_TYPE_TXCAP"
    if lower.endswith(".txt"):
        return "wifi_nvram", "brcm_fw_loader:NVRAM_TCM_TAIL"
    if lower.endswith(".pcfb"):
        return "wifi_pcfb", "brcm_fw_loader:PCIE_CFG_BLOB"
    if lower.endswith(".sig"):
        return "wifi_sig", "brcm_fw_loader:APPLE_SIG"
    if lower.endswith(".man"):
        return "wifi_manifest", "brcm_fw_loader:APPLE_MANIFEST"
    if lower.endswith("-platformconfig.plist"):
        return "wifi_platform_config", "apple-wlan-bt:PLATFORM_CONFIG"
    return "wifi_other", "apple-wlan-bt:AUX"


def detect_active_wifi_stepping(chip_family: str, module_instance: str, active_fwid: str) -> Path | None:
    """Find the exact C-<chip>__s-<step> directory matching the running FWID (or newest stepping)."""
    if not MACOS_WIFI_FW_DIR.is_dir():
        return None
    candidates = sorted(
        p for p in MACOS_WIFI_FW_DIR.iterdir() if p.is_dir() and p.name.startswith(f"C-{chip_family}__s-")
    )
    if not candidates:
        return None
    if module_instance and active_fwid:
        for cand in candidates:
            trx = cand / f"{module_instance}.trx"
            if trx.exists():
                info = inspect_trx_blob(trx)
                if info["fwid"] == active_fwid:
                    return cand
    return candidates[-1]


def infer_board_module(filename: str) -> str:
    m = re.match(r"^P-([a-z0-9]+)", filename)
    if m:
        return m.group(1)
    m = re.match(r"^([a-z0-9]+)-PlatformConfig\.plist$", filename)
    if m:
        return m.group(1)
    m = re.match(r"^([a-z0-9]+)\.", filename)
    if m:
        return m.group(1)
    m = re.search(r"macOS_(?:Willamette_)?([A-Za-z0-9]+?)(?:ES\d+)?_(?:CLPC|OS)", filename)
    if m:
        return m.group(1).lower()
    return "generic"


def copy_and_catalog(
    src: Path,
    dst: Path,
    *,
    out_root: Path,
    pack: str,
    chip: str,
    role: str,
    loader_stage: str,
    target_driver: str,
    win_subpath: str,
    active_fwid: str,
    dry_run: bool,
) -> dict[str, Any]:
    resolved_src = src.resolve()
    src_stat = resolved_src.stat()
    if not stat.S_ISREG(src_stat.st_mode):
        raise RuntimeError(f"REFUSED: source '{src}' -> '{resolved_src}' is not a regular file.")

    # Anti-path-traversal: destination must stay strictly inside out_root and never traverse symlinks
    resolved_root = out_root.resolve()
    resolved_dst = dst.resolve(strict=False)
    try:
        resolved_dst.relative_to(resolved_root)
    except ValueError as exc:
        raise RuntimeError(f"REFUSED: destination '{dst}' escapes output root '{resolved_root}'.") from exc
    if dst.is_symlink():
        raise RuntimeError(f"REFUSED: destination '{dst}' is a symlink.")

    src_sha256 = sha256_file(resolved_src)
    size_bytes = src_stat.st_size

    if not dry_run:
        dst.parent.mkdir(parents=True, exist_ok=True)
        # Use copyfile (not copy2) so macOS SIP/SF_RESTRICTED chflags on /usr/share/firmware are not copied
        shutil.copyfile(resolved_src, dst)
        dst_sha256 = sha256_file(dst)
        if dst_sha256 != src_sha256:
            raise RuntimeError(f"SHA-256 verification failed after copy: {dst}")

    entry: dict[str, Any] = {
        "pack": pack,
        "chip": chip,
        "board_module": infer_board_module(src.name),
        "role": role,
        "filename": src.name,
        "source_path": str(src),
        "resolved_source_path": str(resolved_src),
        "was_symlink": src.is_symlink(),
        "extracted_path": str(dst),
        "size_bytes": size_bytes,
        "sha256": src_sha256,
        "target_driver": target_driver,
        "driver_loader_stage": loader_stage,
        "windows_target_path": f"C:\\Windows\\System32\\drivers\\asiwin-firmware\\{win_subpath}",
    }

    if role == "wifi_trx":
        trx_meta = inspect_trx_blob(resolved_src)
        entry["trx_metadata"] = trx_meta
        entry["matches_active_host_fwid"] = bool(active_fwid and trx_meta["fwid"] == active_fwid)

    return entry


def is_sku_alias_name(name: str) -> bool:
    return any(sfx in name for sfx in SKU_SUFFIXES)


def iter_files_readonly(
    root: Path,
    *,
    max_depth: int = 4,
    excluded_top_dirs: set[str] | None = None,
) -> list[Path]:
    """Bounded read-only filesystem walk that gracefully ignores SIP/permission errors."""
    found: list[Path] = []
    if not root.exists() or not root.is_dir():
        return found

    def _walk(cur: Path, depth: int) -> None:
        if depth > max_depth:
            return
        try:
            items = sorted(cur.iterdir(), key=lambda p: p.name)
        except OSError:
            return
        for item in items:
            if item.name.startswith("."):
                continue
            try:
                if item.is_dir():
                    if depth == 0 and excluded_top_dirs and item.name.lower() in excluded_top_dirs:
                        continue
                    if not item.is_symlink():
                        _walk(item, depth + 1)
                elif item.is_file():
                    found.append(item)
            except OSError:
                continue

    _walk(root, 0)
    return found


def classify_isp_role(path: Path) -> tuple[str, str]:
    lower = path.name.lower()
    if "setfile" in lower or lower.endswith(".cal"):
        return "isp_calibration", "apple-camera:ISP_SETFILE_CALIBRATION"
    if lower.endswith((".im4p", ".bin", ".fw")):
        return "isp_fw", "apple-camera:ISP_RTKIT_FW"
    if lower.endswith((".plist", ".json")):
        return "isp_metadata", "apple-camera:ISP_CONFIG"
    return "isp_other", "apple-camera:ISP_AUX"


def is_apple_isp_candidate(path: Path, root: Path) -> bool:
    """Match genuine Apple ISP Camera firmware & setfiles while ignoring unrelated vendor dirs."""
    try:
        rel = path.relative_to(root)
    except ValueError:
        rel = Path(path.name)
    rel_parts_lower = [p.lower() for p in rel.parts]
    name_lower = path.name.lower()
    suffix_lower = path.suffix.lower()

    # Anything explicitly placed in /usr/share/firmware/isp/ or an explicit --extra-isp-dir
    if root == MACOS_ISP_SHARE_FW_DIR:
        return True

    dir_parts = rel_parts_lower[:-1]
    in_isp_dir = any(
        d in {"isp", "appleisp", "cisp"} or "appleisp" in d or "cisp" in d
        for d in dir_parts
    )
    name_matches = any(
        tok in name_lower for tok in ("appleisp", "cisp", "setfile", "isp_fw", "isp-fw", "isp.im4p")
    )
    if in_isp_dir:
        return (suffix_lower in ISP_CANDIDATE_EXTENSIONS) or (suffix_lower == "")
    if name_matches:
        return (suffix_lower in ISP_CANDIDATE_EXTENSIONS) or ("setfile" in name_lower)
    return False


def classify_agx_role(path: Path) -> tuple[str, str]:
    lower = path.name.lower()
    if lower.endswith((".im4p", ".bin", ".fw", ".elf", ".macho")):
        return "agx_fw", "apple-agx:AGX_GFX_ASC_FW"
    if lower.endswith((".plist", ".json")):
        return "agx_metadata", "apple-agx:AGX_FW_METADATA"
    return "agx_other", "apple-agx:AGX_AUX"


def is_apple_agx_candidate(path: Path, root: Path) -> bool:
    """Match Apple AGX / GFX-ASC GPU firmware or metadata blobs without false positives."""
    try:
        rel = path.relative_to(root)
    except ValueError:
        rel = Path(path.name)
    rel_parts_lower = [p.lower() for p in rel.parts]
    name_lower = path.name.lower()
    suffix_lower = path.suffix.lower()

    dir_parts = rel_parts_lower[:-1]
    in_agx_dir = any(
        d in {"agx", "appleagx", "gfx", "gfx-asc"} or "appleagx" in d
        for d in dir_parts
    )
    name_matches = any(
        tok in name_lower
        for tok in ("appleagx", "agx_fw", "agx-fw", "agx.im4p", "gfx-asc", "gfx_fw", "gfx-fw", "gfx.im4p")
    )
    if in_agx_dir:
        return (suffix_lower in AGX_CANDIDATE_EXTENSIONS) or (suffix_lower == "")
    if name_matches:
        return suffix_lower in AGX_CANDIDATE_EXTENSIONS
    return False


def discover_and_stage_optional_subsystem(
    *,
    subsystem: str,
    pack_name: str,
    chip_label: str,
    target_driver: str,
    out_subdir: Path,
    win_prefix: str,
    scan_roots: list[tuple[Path, set[str] | None, bool]],
    matcher: Any,
    classifier: Any,
    host_dt_meta: dict[str, Any],
    active_fwid: str,
    dry_run: bool,
    skipped: bool,
    not_present_note: str,
) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    """Gracefully discover & stage optional macOS firmware blobs (ISP / AGX) without ever failing."""
    scanned_paths: list[dict[str, Any]] = []
    staged_entries: list[dict[str, Any]] = []

    if skipped:
        return [], {
            "subsystem": subsystem,
            "status": "skipped",
            "staged_dir": str(out_subdir),
            "blobs_found": 0,
            "scanned_paths": [],
            "host_dt_metadata": host_dt_meta,
            "notes": f"Skipped by CLI flag (--skip-{subsystem}).",
        }

    seen_resolved: set[Path] = set()
    used_rel_names: set[str] = set()

    for root, excluded, accept_all in scan_roots:
        exists = root.is_dir()
        scanned_paths.append({"path": str(root), "exists": exists})
        if not exists:
            continue
        for candidate in iter_files_readonly(root, max_depth=4, excluded_top_dirs=excluded):
            if not accept_all and not matcher(candidate, root):
                continue
            try:
                resolved = candidate.resolve()
            except OSError:
                continue
            if resolved in seen_resolved:
                continue
            seen_resolved.add(resolved)

            try:
                rel = candidate.relative_to(root)
            except ValueError:
                rel = Path(candidate.name)
            rel_posix = rel.as_posix()
            if rel_posix in used_rel_names:
                base_rel = Path(f"{root.name}_{rel.name}")
                cand_rel = base_rel
                suffix_idx = 2
                while cand_rel.as_posix() in used_rel_names:
                    cand_rel = Path(f"{root.name}_{suffix_idx}_{rel.name}")
                    suffix_idx += 1
                rel = cand_rel
                rel_posix = rel.as_posix()
            used_rel_names.add(rel_posix)

            role, stage = classifier(candidate)
            win_rel = rel_posix.replace("/", "\\")
            try:
                entry = copy_and_catalog(
                    candidate,
                    out_subdir / rel,
                    out_root=out_subdir,
                    pack=pack_name,
                    chip=chip_label,
                    role=role,
                    loader_stage=stage,
                    target_driver=target_driver,
                    win_subpath=f"{win_prefix}\\{win_rel}",
                    active_fwid=active_fwid,
                    dry_run=dry_run,
                )
                staged_entries.append(entry)
            except OSError:
                # Gracefully ignore SIP-protected / unreadable files
                continue

    status = "staged" if staged_entries else "not_present_on_host"
    summary: dict[str, Any] = {
        "subsystem": subsystem,
        "status": status,
        "staged_dir": str(out_subdir),
        "blobs_found": len(staged_entries),
        "scanned_paths": scanned_paths,
        "host_dt_metadata": host_dt_meta,
        "notes": (
            f"Staged {len(staged_entries)} {subsystem.upper()} blob(s) with SHA-256 verification."
            if staged_entries
            else not_present_note
        ),
    }

    if not dry_run:
        out_subdir.mkdir(parents=True, exist_ok=True)
        meta_path = out_subdir / f"{subsystem}_discovery_metadata.json"
        meta_payload = {
            **summary,
            "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
            "blobs": [
                {
                    "filename": e["filename"],
                    "role": e["role"],
                    "size_bytes": e["size_bytes"],
                    "sha256": e["sha256"],
                    "extracted_path": e["extracted_path"],
                }
                for e in staged_entries
            ],
        }
        meta_path.write_text(json.dumps(meta_payload, indent=2) + "\n", encoding="utf-8")

    return staged_entries, summary


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Safe read-only local macOS Broadcom Wi-Fi/BT, Apple ISP Camera & "
            "Apple AGX GPU firmware extractor and metadata cataloger."
        )
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=DEFAULT_OUT_DIR,
        help=f"Strictly local output directory outside git repo (default: {DEFAULT_OUT_DIR})",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Scan and verify without copying firmware blobs to disk.",
    )
    parser.add_argument(
        "--clean",
        action="store_true",
        help="Clean existing firmware-pack output directory before extracting.",
    )
    parser.add_argument(
        "--skip-isp",
        action="store_true",
        help="Skip optional read-only Apple ISP Camera firmware & calibration discovery.",
    )
    parser.add_argument(
        "--skip-agx",
        action="store_true",
        help="Skip optional read-only Apple AGX GPU firmware metadata discovery.",
    )
    parser.add_argument(
        "--extra-isp-dir",
        type=Path,
        action="append",
        default=[],
        help="Optional extra local read-only directory to scan for Apple ISP blobs/setfiles.",
    )
    parser.add_argument(
        "--extra-agx-dir",
        type=Path,
        action="append",
        default=[],
        help="Optional extra local read-only directory to scan for Apple AGX firmware blobs.",
    )
    args = parser.parse_args()

    out_dir: Path = args.out_dir.resolve()
    assert_safe_output_dir(out_dir)

    if args.clean and not args.dry_run and out_dir.exists():
        shutil.rmtree(out_dir)
    if not args.dry_run:
        out_dir.mkdir(parents=True, exist_ok=True)

    host_hw = probe_host_hardware()
    wlan = host_hw["wlan"]
    active_chip_num = wlan["active_chip_family"].replace("BCM", "")
    module_inst = wlan["module_instance"]
    active_fwid = wlan["active_macos_fwid"]

    scanned_dirs = [
        {"path": str(MACOS_WIFI_FW_DIR), "exists": MACOS_WIFI_FW_DIR.is_dir()},
        {"path": str(MACOS_BT_FW_DIR), "exists": MACOS_BT_FW_DIR.is_dir()},
        {"path": str(MACOS_ISP_SHARE_FW_DIR), "exists": MACOS_ISP_SHARE_FW_DIR.is_dir()},
        {"path": str(MACOS_STANDALONE_FW_DIR), "exists": MACOS_STANDALONE_FW_DIR.is_dir()},
        {"path": str(MACOS_SYS_FW_DIR), "exists": MACOS_SYS_FW_DIR.is_dir()},
    ]

    entries: list[dict[str, Any]] = []

    # -------------------------------------------------------------------------
    # Pack 1: Active host hardware pack (Mac16,5 / J616cAP -> BCM4388 C2 hostomel)
    # -------------------------------------------------------------------------
    active_step_dir = detect_active_wifi_stepping(active_chip_num, module_inst, active_fwid)
    active_step_name = active_step_dir.name if active_step_dir else f"C-{active_chip_num}__s-unknown"
    active_chip_label = f"BCM{active_chip_num}" + (
        active_step_name.split("__s-")[-1] if "__s-" in active_step_name else ""
    )
    active_pack_name = f"host-active-{active_chip_label.lower()}-{module_inst or 'default'}"

    if active_step_dir and module_inst:
        wifi_pack_dir = out_dir / active_pack_name / "wifi" / active_step_name
        for f in sorted(active_step_dir.iterdir()):
            if not f.is_file():
                continue
            if is_sku_alias_name(f.name):
                continue
            if f.name.startswith(f"{module_inst}.") or f.name.startswith(f"P-{module_inst}_"):
                role, stage = classify_wifi_role(f.name)
                entries.append(
                    copy_and_catalog(
                        f,
                        wifi_pack_dir / f.name,
                        out_root=out_dir,
                        pack=active_pack_name,
                        chip=active_chip_label,
                        role=role,
                        loader_stage=stage,
                        target_driver="AppleWlanBt.sys (drivers/apple-wlan-bt)",
                        win_subpath=f"wifi\\{active_step_name}\\{f.name}",
                        active_fwid=active_fwid,
                        dry_run=args.dry_run,
                    )
                )

        plat_plist = MACOS_WIFI_FW_DIR / f"{module_inst}-PlatformConfig.plist"
        if plat_plist.is_file():
            role, stage = classify_wifi_role(plat_plist.name)
            entries.append(
                copy_and_catalog(
                    plat_plist,
                    out_dir / active_pack_name / "wifi" / plat_plist.name,
                    out_root=out_dir,
                    pack=active_pack_name,
                    chip=active_chip_label,
                    role=role,
                    loader_stage=stage,
                    target_driver="AppleWlanBt.sys (drivers/apple-wlan-bt)",
                    win_subpath=f"wifi\\{plat_plist.name}",
                    active_fwid=active_fwid,
                    dry_run=args.dry_run,
                )
            )

    # Active host Bluetooth blobs (e.g. BCM4388C2_*Hostomel*.bin / .ptb)
    if MACOS_BT_FW_DIR.is_dir() and module_inst:
        bt_pack_dir = out_dir / active_pack_name / "bluetooth"
        mod_lower = module_inst.lower()
        chip_prefix = active_chip_label.upper()
        for f in sorted(MACOS_BT_FW_DIR.iterdir()):
            if not f.is_file():
                continue
            if f.name.upper().startswith(chip_prefix) and mod_lower in f.name.lower():
                role = "bt_fw" if f.suffix.lower() == ".bin" else "bt_ptb"
                stage = (
                    "apple-wlan-bt:BT_PCIE_PATCHRAM"
                    if role == "bt_fw"
                    else "apple-wlan-bt:BT_POWER_TABLE"
                )
                entries.append(
                    copy_and_catalog(
                        f,
                        bt_pack_dir / f.name,
                        out_root=out_dir,
                        pack=active_pack_name,
                        chip=active_chip_label,
                        role=role,
                        loader_stage=stage,
                        target_driver="AppleWlanBt.sys (drivers/apple-wlan-bt)",
                        win_subpath=f"bluetooth\\{f.name}",
                        active_fwid=active_fwid,
                        dry_run=args.dry_run,
                    )
                )

    # -------------------------------------------------------------------------
    # Pack 2: Broadcom BCM4387 C2 pack (M1/M2/M3 Apple Silicon Wi-Fi & BT)
    # -------------------------------------------------------------------------
    bcm4387_dir = MACOS_WIFI_FW_DIR / "C-4387__s-C2"
    if bcm4387_dir.is_dir():
        b4387_wifi_out = out_dir / "bcm4387-c2" / "wifi" / "C-4387__s-C2"
        boards_seen: set[str] = set()
        for f in sorted(bcm4387_dir.iterdir()):
            if not f.is_file():
                continue
            if is_sku_alias_name(f.name):
                continue
            role, stage = classify_wifi_role(f.name)
            board = infer_board_module(f.name)
            if board != "generic":
                boards_seen.add(board)
            entries.append(
                copy_and_catalog(
                    f,
                    b4387_wifi_out / f.name,
                    out_root=out_dir,
                    pack="bcm4387-c2",
                    chip="BCM4387C2",
                    role=role,
                    loader_stage=stage,
                    target_driver="AppleWlanBt.sys (drivers/apple-wlan-bt)",
                    win_subpath=f"wifi\\C-4387__s-C2\\{f.name}",
                    active_fwid=active_fwid,
                    dry_run=args.dry_run,
                )
            )
        for board in sorted(boards_seen):
            plist = MACOS_WIFI_FW_DIR / f"{board}-PlatformConfig.plist"
            if plist.is_file():
                role, stage = classify_wifi_role(plist.name)
                entries.append(
                    copy_and_catalog(
                        plist,
                        out_dir / "bcm4387-c2" / "wifi" / plist.name,
                        out_root=out_dir,
                        pack="bcm4387-c2",
                        chip="BCM4387C2",
                        role=role,
                        loader_stage=stage,
                        target_driver="AppleWlanBt.sys (drivers/apple-wlan-bt)",
                        win_subpath=f"wifi\\{plist.name}",
                        active_fwid=active_fwid,
                        dry_run=args.dry_run,
                    )
                )

    if MACOS_BT_FW_DIR.is_dir():
        b4387_bt_out = out_dir / "bcm4387-c2" / "bluetooth"
        for f in sorted(MACOS_BT_FW_DIR.iterdir()):
            if not f.is_file():
                continue
            if f.name.upper().startswith("BCM4387C2"):
                role = "bt_fw" if f.suffix.lower() == ".bin" else "bt_ptb"
                stage = (
                    "apple-wlan-bt:BT_PCIE_PATCHRAM"
                    if role == "bt_fw"
                    else "apple-wlan-bt:BT_POWER_TABLE"
                )
                entries.append(
                    copy_and_catalog(
                        f,
                        b4387_bt_out / f.name,
                        out_root=out_dir,
                        pack="bcm4387-c2",
                        chip="BCM4387C2",
                        role=role,
                        loader_stage=stage,
                        target_driver="AppleWlanBt.sys (drivers/apple-wlan-bt)",
                        win_subpath=f"bluetooth\\{f.name}",
                        active_fwid=active_fwid,
                        dry_run=args.dry_run,
                    )
                )

    # -------------------------------------------------------------------------
    # Pack 3 (Optional Read-Only): Apple ISP Camera Firmware & Calibration Blobs
    # -------------------------------------------------------------------------
    soc_label = host_hw["soc_compatible"] or host_hw["hw_model"]
    isp_roots: list[tuple[Path, set[str] | None, bool]] = [
        (MACOS_ISP_SHARE_FW_DIR, None, True),
        (MACOS_STANDALONE_FW_DIR, STANDALONE_EXCLUDED_TOP_DIRS, False),
        (MACOS_SYS_FW_DIR, None, False),
    ]
    for extra in args.extra_isp_dir:
        isp_roots.append((extra.resolve(), None, True))

    isp_entries, isp_discovery = discover_and_stage_optional_subsystem(
        subsystem="isp",
        pack_name="apple-isp",
        chip_label=soc_label,
        target_driver="AppleCamera.sys (drivers/apple-camera)",
        out_subdir=out_dir / "isp",
        win_prefix="isp",
        scan_roots=isp_roots,
        matcher=is_apple_isp_candidate,
        classifier=classify_isp_role,
        host_dt_meta=host_hw["isp"],
        active_fwid=active_fwid,
        dry_run=args.dry_run,
        skipped=args.skip_isp,
        not_present_note=(
            "No raw Apple ISP camera firmware or setfile blobs exposed under scanned macOS paths "
            "(expected when macOS SIP / Preboot img4 sealing hides ISP firmware; iBoot pre-loads "
            "ISP segments on Apple Silicon hosts)."
        ),
    )
    entries.extend(isp_entries)

    # -------------------------------------------------------------------------
    # Pack 4 (Optional Read-Only): Apple AGX GPU Firmware & Metadata Discovery
    # -------------------------------------------------------------------------
    agx_roots: list[tuple[Path, set[str] | None, bool]] = [
        (MACOS_STANDALONE_FW_DIR, STANDALONE_EXCLUDED_TOP_DIRS, False),
        (MACOS_SYS_FW_DIR, None, False),
    ]
    for extra in args.extra_agx_dir:
        agx_roots.append((extra.resolve(), None, True))

    agx_entries, agx_discovery = discover_and_stage_optional_subsystem(
        subsystem="agx",
        pack_name="apple-agx",
        chip_label=soc_label,
        target_driver="AppleAgx.sys (drivers/apple-agx)",
        out_subdir=out_dir / "agx",
        win_prefix="agx",
        scan_roots=agx_roots,
        matcher=is_apple_agx_candidate,
        classifier=classify_agx_role,
        host_dt_meta=host_hw["agx"],
        active_fwid=active_fwid,
        dry_run=args.dry_run,
        skipped=args.skip_agx,
        not_present_note=(
            "No raw Apple AGX / GFX-ASC firmware blobs exposed under scanned macOS paths "
            "(expected when macOS SIP / Preboot img4 sealing keeps gfx-asc firmware inside "
            "the signed Preboot firmware bundle)."
        ),
    )
    entries.extend(agx_entries)

    # Summarize counts by pack and role
    by_pack: dict[str, dict[str, int]] = {}
    total_bytes = 0
    active_fwid_verified = False
    for e in entries:
        total_bytes += e["size_bytes"]
        pack_stats = by_pack.setdefault(e["pack"], {"files": 0, "bytes": 0})
        pack_stats["files"] += 1
        pack_stats["bytes"] += e["size_bytes"]
        if e.get("matches_active_host_fwid"):
            active_fwid_verified = True

    driver_mappings = {
        "AppleWlanBt.sys": {
            "driver_source": "drivers/apple-wlan-bt",
            "active_host_pack": active_pack_name,
            "active_host_chip": active_chip_label,
            "active_host_module": module_inst,
            "active_host_fwid": active_fwid,
            "active_host_fwid_matched": active_fwid_verified,
            "bcm4387_compat_pack": "bcm4387-c2",
            "loader_components": {
                "wifi_trx": "brcm_fw_loader.c -> BAR2 TCM firmware upload",
                "wifi_clm": "brcm_fw_loader.c -> BRCM_DLOAD_TYPE_CLM (clmload)",
                "wifi_txcap": "brcm_fw_loader.c -> BRCM_DLOAD_TYPE_TXCAP (txcapload)",
                "wifi_nvram": "brcm_fw_loader.c -> NVRAM key=value null-delimited tail",
                "bt_fw": "AppleWlanBt Bluetooth PCIe HCI patchram upload",
                "bt_ptb": "AppleWlanBt Bluetooth regulatory power table",
            },
        },
        "AppleCamera.sys": {
            "driver_source": "drivers/apple-camera",
            "pack": "apple-isp",
            "discovery_status": isp_discovery["status"],
            "staged_dir": isp_discovery["staged_dir"],
            "blobs_found": isp_discovery["blobs_found"],
            "host_dt_node": host_hw["isp"]["dt_node"],
            "host_pre_loaded_by_iboot": host_hw["isp"]["pre_loaded_by_iboot"],
            "loader_components": {
                "isp_fw": "AppleCamera.sys -> RTKit v12 / DART-ISP firmware loader",
                "isp_calibration": "AppleCamera.sys -> ISP sensor calibration / setfile loader",
            },
        },
        "AppleAgx.sys": {
            "driver_source": "drivers/apple-agx",
            "pack": "apple-agx",
            "discovery_status": agx_discovery["status"],
            "staged_dir": agx_discovery["staged_dir"],
            "blobs_found": agx_discovery["blobs_found"],
            "host_asc_node": host_hw["agx"]["asc_node"],
            "host_asc_compatible": host_hw["agx"]["asc_compatible"],
            "loader_components": {
                "agx_fw": "AppleAgx.sys -> GFX-ASC firmware / UAT VMID=0 boot metadata",
            },
        },
    }

    manifest = {
        "schema_version": 2,
        "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "legal_notice": (
            "Extracted locally (read-only) from this Mac's installed macOS firmware store "
            "for local Windows 11 ARM64 driver bring-up on the same machine, analogous to "
            "Asahi Linux's installer. NEVER commit Apple firmware blobs to git."
        ),
        "dry_run": args.dry_run,
        "output_dir": str(out_dir),
        "host_hardware": host_hw,
        "scanned_directories": scanned_dirs,
        "optional_firmware_discovery": {
            "isp": isp_discovery,
            "agx": agx_discovery,
        },
        "summary": {
            "total_blobs": len(entries),
            "total_bytes": total_bytes,
            "active_host_fwid_verified": active_fwid_verified,
            "isp_status": isp_discovery["status"],
            "agx_status": agx_discovery["status"],
            "packs": by_pack,
        },
        "driver_mappings": driver_mappings,
        "blobs": entries,
    }

    manifest_path = out_dir / "firmware_manifest.json"
    if not args.dry_run:
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print("=== Local macOS Apple Firmware Extractor & Cataloger (READ-ONLY) ===")
    print(
        f"Host          : {host_hw['hw_model']} ({host_hw['board_compatible']} / {host_hw['soc_compatible']})"
    )
    print(
        f"Active WLAN   : PCI {wlan['pci_vendor_id']}:{wlan['pci_device_id']} "
        f"(subsys {wlan['pci_subsystem_vendor_id']}:{wlan['pci_subsystem_id']}, rev {wlan['pci_revision_id']}) "
        f"| chip={active_chip_label} | module={module_inst} | sku={wlan['antenna_sku']}"
    )
    print(
        f"Active FWID   : {active_fwid or 'unknown'} "
        f"(matched_in_trx={active_fwid_verified})"
    )
    print(
        f"Active BT     : {host_hw['bluetooth']['dt_compatible']} "
        f"({host_hw['bluetooth']['vendor_id']}:{host_hw['bluetooth']['product_id']})"
    )
    print(
        f"Apple ISP     : node={host_hw['isp']['dt_node'] or 'none'} "
        f"| pre_loaded={host_hw['isp']['pre_loaded_by_iboot']} "
        f"| status={isp_discovery['status']} (blobs={isp_discovery['blobs_found']})"
    )
    print(
        f"Apple AGX     : node={host_hw['agx']['asc_node'] or 'none'} "
        f"({host_hw['agx']['asc_compatible'] or 'unknown'}) "
        f"| status={agx_discovery['status']} (blobs={agx_discovery['blobs_found']})"
    )
    print(f"Output Pack   : {out_dir}")
    print()
    for pack_name, stats in by_pack.items():
        print(f"  [PACK] {pack_name:32s} : {stats['files']:3d} blobs ({stats['bytes'] / (1024 * 1024):.2f} MiB)")
    print()
    print("Key Active Host Blobs:")
    for e in entries:
        if e["pack"] == active_pack_name:
            tag = ""
            if e.get("matches_active_host_fwid"):
                tag = f" [EXACT FWID MATCH: {e['trx_metadata']['fwid']}]"
            print(
                f"  - [{e['role']:20s}] {e['filename']} "
                f"({e['size_bytes']} B, sha256={e['sha256'][:16]}...){tag}"
            )
    print()
    print(f"Total         : {len(entries)} blobs ({total_bytes / (1024 * 1024):.2f} MiB)")
    if not args.dry_run:
        print(f"Manifest      : {manifest_path}")

    return 0 if len(entries) > 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""
Official Microsoft WHQL / Attestation Signing Audit & Submission Packager
for Native Windows 11 ARM64 Apple Silicon Drivers (M2 + M4).

Validates all 10 canonical WDK driver packages:
  1. AppleAns     (drivers/apple-ans)
  2. AppleInput   (drivers/apple-input)
  3. AppleAgx     (drivers/apple-agx)
  4. AppleAudio   (drivers/apple-audio)
  5. ApplePower   (drivers/apple-power)
  6. AppleWlanBt  (drivers/apple-wlan-bt/win)
  7. AppleBt      (drivers/apple-wlan-bt/win_bt)
  8. AppleCamera  (drivers/apple-camera)
  9. AppleMedia   (drivers/apple-media, incl. companion AppleMediaMft.dll)
 10. AppleAne     (drivers/apple-ane)

Plus optional external Borealis WDDM 3D driver packaging:
  - AppleAgxWddm  (--include-wddm / --wddm-dir, Glass / Glass-m4 + Borealis UMDs)

Validation rules (Windows 11 DCH / InfVerif /w / Hardware Dev Center Attestation Signing):
  - [Version] Signature="$WINDOWS NT$", valid ClassGuid, CatalogFile, PnpLockdown=1
  - Valid DriverVer=MM/DD/YYYY,w.x.y.z (valid calendar date & 4-part uint16 version)
  - [Manufacturer] targets NTarm64.10.0...22000 (or NTarm64.10.0...26100 for WDDM 3.2)
  - [DestinationDirs] uses DIRID 13 (Run-from-DriverStore, mandatory for Win11 DCH/WHQL)
  - ServiceBinary uses %13%\\<Driver>.sys (no legacy DIRID 12 / System32\\drivers copies)
  - No forbidden legacy CoInstallers (*.CoInstallers, CoInstallers32, WdfCoInstaller*.dll)
  - Valid PE32+ ARM64 .sys binary (Machine=0xAA64, Magic=0x020B, Subsystem=NATIVE, valid PE checksum)
  - Companion DLL validation (e.g. AppleMedia\\AppleMediaMft.dll) & MakeCab DDF inclusion
  - Cross-checks SourceDisksFiles, CopyFiles, Strings tokens, and DDInstall .NT/.NTarm64 advisories

Also generates:
  - AsiWinDrivers_WHQL.ddf        (MakeCab.exe submission CAB manifest for Partner Center)
  - WHQL_ATTESTATION_GUIDE.md     (Step-by-step EV-signing + Attestation Signing + testsigning=off guide)
  - whql_audit_report.json        (Machine-readable DCH/WHQL compliance report)
"""
from __future__ import annotations

import argparse
import array
import datetime as dt
import hashlib
import json
import os
import re
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Sequence

W11_ROOT = Path(os.environ.get("W11_ROOT") or Path(__file__).resolve().parent.parent.parent)
W11_DEV = Path(os.environ.get("W11_DEV", "/Volumes/w11-dev"))
DRIVERS_ROOT = W11_ROOT / "drivers"
WDK_SIGNED_DIR = Path(os.environ.get("ASIWIN_WDK_SIGNED_DIR") or (W11_DEV / "drivers-build" / "wdk-signed"))
MACOS_PE32_DIR = W11_DEV / "drivers-build" / "macos-pe32"
DEFAULT_OUT_DIR = (
    (W11_DEV / "drivers-build" / "whql-submission")
    if W11_DEV.is_dir()
    else (Path(__file__).resolve().parent / "whql-submission")
)

IMAGE_FILE_MACHINE_ARM64 = 0xAA64
IMAGE_FILE_MACHINE_AMD64 = 0x8664  # Valid COFF machine header for ARM64EC DLLs (*_ec.dll)
PE32_PLUS_MAGIC = 0x020B
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_SUBSYSTEM_WINDOWS_GUI = 2
IMAGE_SUBSYSTEM_WINDOWS_CUI = 3
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100

REQUIRED_ARCH_DECORATION = "NTarm64.10.0...22000"
WDDM_ARCH_DECORATION = "NTarm64.10.0...26100"
GUID_RE = re.compile(r"^\{[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\}$")
DRIVER_VER_RE = re.compile(r"^(\d{1,2})/(\d{1,2})/(\d{4})\s*,\s*(\d+)\.(\d+)\.(\d+)\.(\d+)$")


@dataclass(frozen=True)
class DriverSpec:
    name: str
    dir_name: str
    inf_name: str
    sys_name: str
    description: str
    win_subdir: str = "win"
    companion_files: tuple[str, ...] = ()
    allowed_arch_decorations: tuple[str, ...] = (REQUIRED_ARCH_DECORATION,)
    optional_external: bool = False
    external_search_dirs: tuple[Path, ...] = ()


CANONICAL_DRIVERS: tuple[DriverSpec, ...] = (
    DriverSpec("AppleAns", "apple-ans", "AppleAns.inf", "AppleAns.sys", "Apple ANS2 NVMe StorPort Miniport"),
    DriverSpec("AppleInput", "apple-input", "AppleInput.inf", "AppleInput.sys", "Apple SPI-HID / DockChannel MTP Input"),
    DriverSpec("AppleAgx", "apple-agx", "AppleAgx.inf", "AppleAgx.sys", "Apple AGX WDDM 3.x / DCP Display & GPU"),
    DriverSpec("AppleAudio", "apple-audio", "AppleAudio.inf", "AppleAudio.sys", "Apple Silicon ACX Audio & Speaker DSP"),
    DriverSpec("ApplePower", "apple-power", "ApplePower.inf", "ApplePower.sys", "Apple PEP DVFS / SMC Battery / USB-C PD"),
    DriverSpec("AppleWlanBt", "apple-wlan-bt", "AppleWlanBt.inf", "AppleWlanBt.sys", "Apple Broadcom WiFiCx PCIe WLAN"),
    DriverSpec(
        "AppleBt",
        "apple-wlan-bt",
        "AppleBt.inf",
        "AppleBt.sys",
        "Apple Broadcom Bluetooth 5.3 PCIe BTHX Transport",
        win_subdir="win_bt",
    ),
    DriverSpec("AppleCamera", "apple-camera", "AppleCamera.inf", "AppleCamera.sys", "Apple ISP / FaceTime Camera AVStream"),
    DriverSpec(
        "AppleMedia",
        "apple-media",
        "AppleMedia.inf",
        "AppleMedia.sys",
        "Apple Hardware Media Engine (AVD/AVE/AJP/APR) + COM MFT",
        companion_files=("AppleMediaMft.dll",),
    ),
    DriverSpec("AppleAne", "apple-ane", "AppleAne.inf", "AppleAne.sys", "Apple Neural Engine (ANE H13/H14/H16 NPU)"),
)

OPTIONAL_WDDM_DRIVER = DriverSpec(
    name="AppleAgxWddm",
    dir_name="apple-agx-wddm",
    inf_name="AppleAgxWddm.inf",
    sys_name="AppleAgxWddm.sys",
    description="Borealis Apple AGX/DCP Full WDDM 3D Miniport + Borealis UMDs (external)",
    win_subdir="",
    companion_files=(
        "AuroraD3D11Triton.dll",
        "AuroraD3D12.dll",
        "AuroraD3D12_arm64.dll",
        "AuroraD3D12_ec.dll",
        "dxvk_d3d11.dll",
        "dxvk_dxgi.dll",
        "vulkan_asahi.dll",
        "asahi_d3dkmt_icd.json",
    ),
    allowed_arch_decorations=(REQUIRED_ARCH_DECORATION, WDDM_ARCH_DECORATION),
    optional_external=True,
    external_search_dirs=(
        W11_DEV / "borealis-build" / "Glass-m4" / "build" / "apple-agx-wddm",
        W11_DEV / "borealis-build" / "Glass" / "build" / "apple-agx-wddm",
    ),
)


@dataclass
class InfDocument:
    path: Path
    sections: dict[str, list[tuple[int, str]]] = field(default_factory=dict)
    section_names_orig: dict[str, str] = field(default_factory=dict)
    raw_lines: list[str] = field(default_factory=list)

    def get_section(self, name: str) -> list[tuple[int, str]]:
        return self.sections.get(name.lower(), [])

    def has_section(self, name: str) -> bool:
        return name.lower() in self.sections

    def get_kv_map(self, section: str) -> dict[str, tuple[int, str]]:
        out: dict[str, tuple[int, str]] = {}
        for lineno, line in self.get_section(section):
            if "=" in line:
                k, v = line.split("=", 1)
                out[k.strip().lower()] = (lineno, v.strip())
        return out


def _strip_inf_comment(line: str) -> str:
    """Remove `;` comments outside quoted strings."""
    in_quotes = False
    out: list[str] = []
    for ch in line:
        if ch == '"':
            in_quotes = not in_quotes
        elif ch == ";" and not in_quotes:
            break
        out.append(ch)
    return "".join(out).strip()


def parse_inf(path: Path) -> InfDocument:
    raw_bytes = path.read_bytes()
    if raw_bytes.startswith((b"\xff\xfe", b"\xfe\xff")):
        text = raw_bytes.decode("utf-16")
    elif raw_bytes.startswith(b"\xef\xbb\xbf"):
        text = raw_bytes.decode("utf-8-sig")
    else:
        text = raw_bytes.decode("utf-8", errors="replace")

    doc = InfDocument(path=path, raw_lines=text.splitlines())
    current_sec: str | None = None
    for idx, raw_line in enumerate(doc.raw_lines, start=1):
        cleaned = _strip_inf_comment(raw_line)
        if not cleaned:
            continue
        if cleaned.startswith("[") and cleaned.endswith("]"):
            sec_name = cleaned[1:-1].strip()
            key = sec_name.lower()
            current_sec = key
            doc.section_names_orig.setdefault(key, sec_name)
            doc.sections.setdefault(key, [])
        elif current_sec is not None:
            doc.sections[current_sec].append((idx, cleaned))
    return doc


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    length = len(data)
    padded = data if (length & 1) == 0 else (data + b"\x00")
    words = array.array("H")
    words.frombytes(padded)
    if sys.byteorder != "little":
        words.byteswap()
    chk_idx = checksum_offset // 2
    total = sum(words) - words[chk_idx] - words[chk_idx + 1]
    while total > 0xFFFF:
        total = (total & 0xFFFF) + (total >> 16)
    return (total + length) & 0xFFFFFFFF


def inspect_pe32plus_arm64(
    sys_path: Path,
    *,
    is_usermode_dll: bool = False,
    allow_arm64ec: bool = False,
    allow_zero_checksum: bool = False,
) -> dict[str, Any]:
    data = sys_path.read_bytes()
    result: dict[str, Any] = {
        "path": str(sys_path),
        "size_bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "valid": False,
        "errors": [],
    }
    if len(data) < 0x40:
        result["errors"].append(f"File too small ({len(data)} bytes)")
        return result

    (e_magic,) = struct.unpack_from("<H", data, 0)
    if e_magic != 0x5A4D:
        result["errors"].append(f"Invalid DOS magic 0x{e_magic:04X} (expected 0x5A4D)")
        return result

    (e_lfanew,) = struct.unpack_from("<I", data, 0x3C)
    if e_lfanew + 24 > len(data) or data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        result["errors"].append(f"Missing PE\\0\\0 signature at 0x{e_lfanew:X}")
        return result

    coff_off = e_lfanew + 4
    machine, num_sections, _ts, _psym, _nsym, opt_hdr_size, _chars = struct.unpack_from("<HHIIIHH", data, coff_off)
    opt_off = coff_off + 20
    if opt_off + opt_hdr_size > len(data) or opt_hdr_size < 112:
        result["errors"].append(f"Invalid OptionalHeader size {opt_hdr_size}")
        return result

    (opt_magic,) = struct.unpack_from("<H", data, opt_off)
    header_checksum, subsystem, dll_chars = struct.unpack_from("<IHH", data, opt_off + 64)
    computed_checksum = compute_pe_checksum(data, opt_off + 64)

    result.update(
        {
            "machine": f"0x{machine:04X}",
            "opt_magic": f"0x{opt_magic:04X}",
            "subsystem": subsystem,
            "sections": num_sections,
            "header_checksum": f"0x{header_checksum:08X}",
            "computed_checksum": f"0x{computed_checksum:08X}",
            "dll_characteristics": f"0x{dll_chars:04X}",
        }
    )

    valid_machines = (IMAGE_FILE_MACHINE_ARM64, IMAGE_FILE_MACHINE_AMD64) if allow_arm64ec else (IMAGE_FILE_MACHINE_ARM64,)
    if machine not in valid_machines:
        expected_str = "0xAA64 (ARM64) or 0x8664 (ARM64EC)" if allow_arm64ec else "0xAA64 (ARM64)"
        result["errors"].append(f"COFF machine 0x{machine:04X} != {expected_str}")
    if num_sections == 0:
        result["errors"].append("COFF header reports 0 sections")
    if opt_magic != PE32_PLUS_MAGIC:
        result["errors"].append(f"OptionalHeader magic 0x{opt_magic:04X} != 0x020B (PE32+)")
    if is_usermode_dll:
        if subsystem not in (IMAGE_SUBSYSTEM_WINDOWS_GUI, IMAGE_SUBSYSTEM_WINDOWS_CUI):
            result["errors"].append(f"User-mode DLL PE Subsystem {subsystem} not in (2=GUI, 3=CUI)")
        if header_checksum != 0 and header_checksum != computed_checksum:
            result["errors"].append(
                f"PE checksum mismatch (header=0x{header_checksum:08X}, computed=0x{computed_checksum:08X})"
            )
    else:
        if subsystem != IMAGE_SUBSYSTEM_NATIVE:
            result["errors"].append(f"PE Subsystem {subsystem} != 1 (IMAGE_SUBSYSTEM_NATIVE)")
        if header_checksum == 0:
            if not allow_zero_checksum:
                result["errors"].append("PE header checksum is 0 (must link with /RELEASE)")
        elif header_checksum != computed_checksum:
            result["errors"].append(
                f"PE checksum mismatch (header=0x{header_checksum:08X}, computed=0x{computed_checksum:08X})"
            )
    if not (dll_chars & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE):
        result["errors"].append("Missing IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE (/DYNAMICBASE)")
    if not (dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT):
        result["errors"].append("Missing IMAGE_DLLCHARACTERISTICS_NX_COMPAT (/NXCOMPAT)")

    result["valid"] = len(result["errors"]) == 0
    return result


def resolve_sys_candidates(
    spec: DriverSpec,
    binaries_dir: Path | None,
    *,
    wdk_signed_dir: Path = WDK_SIGNED_DIR,
    extra_dirs: Sequence[Path] = (),
) -> dict[str, Path]:
    found: dict[str, Path] = {}
    if binaries_dir:
        for cand in (binaries_dir / spec.name / spec.sys_name, binaries_dir / spec.sys_name):
            if cand.is_file():
                found["custom"] = cand
                break
        return found

    for idx, d in enumerate(extra_dirs):
        cand = d / spec.sys_name
        if cand.is_file():
            found[f"external_{idx}" if idx else "external"] = cand
            break

    wdk_cand = wdk_signed_dir / spec.name / spec.sys_name
    if wdk_cand.is_file():
        found["tier_b_wdk"] = wdk_cand

    macos_cand = MACOS_PE32_DIR / spec.sys_name
    if macos_cand.is_file():
        found["tier_a_macos"] = macos_cand

    return found


def resolve_companion_file(
    spec: DriverSpec,
    filename: str,
    binaries_dir: Path | None,
    *,
    wdk_signed_dir: Path = WDK_SIGNED_DIR,
    extra_dirs: Sequence[Path] = (),
) -> Path | None:
    search_paths: list[Path] = []
    if binaries_dir:
        search_paths.extend([binaries_dir / spec.name / filename, binaries_dir / filename])
    for d in extra_dirs:
        search_paths.append(d / filename)
    search_paths.extend(
        [
            wdk_signed_dir / spec.name / filename,
            wdk_signed_dir / Path(filename).stem / filename,
            W11_DEV / "borealis-build" / "out" / "mesa-m4-latest" / "bin" / filename,
            W11_DEV / "borealis-build" / "out" / "mesa-m4-latest" / "icd" / filename,
            W11_DEV / "m4-stage" / "borealis-wddm-umd" / filename,
            W11_DEV / "borealis-build" / "out" / "borealis-umd-bundle-t8112" / filename,
        ]
    )
    for cand in search_paths:
        if cand.is_file():
            return cand
    return None


def audit_driver(
    spec: DriverSpec,
    binaries_dir: Path | None = None,
    *,
    wdk_signed_dir: Path = WDK_SIGNED_DIR,
    external_dir_override: Path | None = None,
) -> dict[str, Any]:
    extra_dirs: list[Path] = []
    if spec.optional_external:
        if external_dir_override is not None:
            extra_dirs.append(external_dir_override)
        extra_dirs.extend(spec.external_search_dirs)
        driver_dir = next((d for d in extra_dirs if (d / spec.inf_name).is_file()), extra_dirs[0] if extra_dirs else Path("/nonexistent"))
        inf_path = driver_dir / spec.inf_name
    else:
        driver_dir = DRIVERS_ROOT / spec.dir_name
        win_dir = driver_dir / spec.win_subdir if spec.win_subdir else driver_dir
        inf_path = win_dir / spec.inf_name
        if not inf_path.is_file() and win_dir.is_dir():
            infs = sorted(win_dir.glob("*.inf"))
            if infs:
                inf_path = infs[0]

    report: dict[str, Any] = {
        "name": spec.name,
        "dir_name": spec.dir_name,
        "description": spec.description,
        "optional_external": spec.optional_external,
        "present": driver_dir.is_dir() and inf_path.is_file(),
        "inf_path": str(inf_path) if inf_path.is_file() else None,
        "status": "PENDING",
        "driver_ver": None,
        "catalog_file": None,
        "hardware_ids": [],
        "companion_files": list(spec.companion_files),
        "staged_companion_files": [],
        "checks": {},
        "binaries": {},
        "errors": [],
        "warnings": [],
    }

    if not driver_dir.is_dir():
        msg = (
            f"Optional external driver directory '{spec.name}' not mounted/present."
            if spec.optional_external
            else f"Driver directory '{spec.dir_name}' not present yet (pending implementation)."
        )
        report["warnings"].append(msg)
        return report

    if not inf_path.is_file():
        report["warnings"].append(
            f"Windows driver package INF not present yet at {inf_path}."
        )
        return report

    doc = parse_inf(inf_path)
    errors: list[str] = []
    warnings: list[str] = []
    checks: dict[str, bool] = {}

    strings_kv = doc.get_kv_map("strings")

    # ------------------------------------------------------------------
    # 1. [Version] checks
    # ------------------------------------------------------------------
    ver_kv = doc.get_kv_map("version")
    sig_val = ver_kv.get("signature", (0, ""))[1].strip('"').upper()
    checks["version_signature"] = sig_val == "$WINDOWS NT$"
    if not checks["version_signature"]:
        errors.append(f"[Version] Signature must be \"$WINDOWS NT$\" (got '{sig_val or 'missing'}')")

    pnp_val = ver_kv.get("pnplockdown", (0, ""))[1].strip()
    checks["pnp_lockdown_1"] = pnp_val == "1"
    if not checks["pnp_lockdown_1"]:
        errors.append(f"[Version] PnpLockdown=1 is mandatory for Windows 11 DCH/WHQL (got '{pnp_val or 'missing'}')")

    class_guid = ver_kv.get("classguid", (0, ""))[1].strip()
    checks["valid_class_guid"] = bool(GUID_RE.match(class_guid))
    if not checks["valid_class_guid"]:
        errors.append(f"[Version] Invalid or missing ClassGuid ('{class_guid or 'missing'}')")

    cat_val = (ver_kv.get("catalogfile") or ver_kv.get("catalogfile.ntarm64") or (0, ""))[1].strip()
    report["catalog_file"] = cat_val or None
    checks["catalog_file"] = cat_val.lower().endswith(".cat")
    if not checks["catalog_file"]:
        errors.append(f"[Version] Missing or invalid CatalogFile ('{cat_val or 'missing'}')")

    dver_val = ver_kv.get("driverver", (0, ""))[1].strip()
    report["driver_ver"] = dver_val or None
    dver_ok = False
    m_dv = DRIVER_VER_RE.match(dver_val)
    if m_dv:
        mm, dd, yyyy, v1, v2, v3, v4 = (int(g) for g in m_dv.groups())
        try:
            dt.date(yyyy, mm, dd)
            if 2020 <= yyyy <= 2099 and all(0 <= v <= 65535 for v in (v1, v2, v3, v4)):
                dver_ok = True
        except ValueError:
            dver_ok = False
    checks["valid_driver_ver"] = dver_ok
    if not dver_ok:
        errors.append(f"[Version] Invalid DriverVer '{dver_val or 'missing'}' (expected MM/DD/YYYY,w.x.y.z)")

    # ------------------------------------------------------------------
    # 2. [Manufacturer] & NTarm64.10.0...22000 (or ...26100) model decoration
    # ------------------------------------------------------------------
    allowed_decs_lower = {d.lower(): d for d in spec.allowed_arch_decorations}
    mfg_entries = doc.get_section("manufacturer")
    arm64_model_sections: list[str] = []
    matched_decs: list[str] = []
    for _ln, line in mfg_entries:
        if "=" not in line:
            continue
        _lhs, rhs = line.split("=", 1)
        parts = [p.strip() for p in rhs.split(",") if p.strip()]
        if len(parts) >= 2:
            base_model = parts[0]
            for d in parts[1:]:
                if d.lower() in allowed_decs_lower:
                    dec_canon = allowed_decs_lower[d.lower()]
                    arm64_model_sections.append(f"{base_model}.{dec_canon}")
                    matched_decs.append(dec_canon)

    checks["manufacturer_ntarm64_22000"] = len(arm64_model_sections) > 0
    if not checks["manufacturer_ntarm64_22000"]:
        errors.append(
            f"[Manufacturer] Missing mandatory Windows 11 ARM64 decoration "
            f"(expected one of {list(spec.allowed_arch_decorations)})"
        )

    hw_ids: list[str] = []
    ddinstall_names: list[str] = []
    for msec in arm64_model_sections:
        if not doc.has_section(msec):
            errors.append(f"Declared model section [{msec}] not found in INF")
            continue
        for _ln, line in doc.get_section(msec):
            if "=" not in line:
                continue
            _desc, rhs = line.split("=", 1)
            fields = [f.strip() for f in rhs.split(",")]
            if len(fields) >= 2 and fields[0] and fields[1]:
                ddinstall_names.append(fields[0])
                hw_ids.extend([h for h in fields[1:] if h])

    report["hardware_ids"] = sorted(set(hw_ids))
    checks["models_section_populated"] = len(hw_ids) > 0
    if not checks["models_section_populated"]:
        errors.append("No hardware IDs declared in Windows 11 ARM64 Models section")

    # Advisory: check whether DDInstall sections use .NT / .NTarm64 decoration (InfVerif best practice)
    undecorated_dd: list[str] = []
    for dd in sorted(set(ddinstall_names)):
        suffixes = (".NT", ".NTarm64") + tuple(f".{d}" for d in spec.allowed_arch_decorations)
        has_dec = any(doc.has_section(f"{dd}{suf}") for suf in suffixes)
        if not has_dec:
            if doc.has_section(dd):
                undecorated_dd.append(dd)
            else:
                errors.append(f"DDInstall section [{dd}] (or [{dd}.NT]) referenced by Models not found")
    if undecorated_dd:
        warnings.append(
            f"Undecorated DDInstall section(s) {undecorated_dd}: InfVerif /w recommends '.NT' or '.NTarm64' suffix "
            f"(e.g. [{undecorated_dd[0]}.NT] and [{undecorated_dd[0]}.NT.Services])."
        )

    # ------------------------------------------------------------------
    # 3. [DestinationDirs] Run-from-DriverStore (DIRID 13)
    # ------------------------------------------------------------------
    dest_entries = doc.get_section("destinationdirs")
    dest_ok = len(dest_entries) > 0
    for ln, line in dest_entries:
        if "=" not in line:
            continue
        k, v = (p.strip() for p in line.split("=", 1))
        dirid = v.split(",", 1)[0].strip()
        if dirid != "13":
            dest_ok = False
            errors.append(
                f"[DestinationDirs] line {ln}: '{k}={v}' uses DIRID '{dirid}' instead of '13' "
                "(Run-from-DriverStore is mandatory for Win11 DCH/WHQL)"
            )
    checks["destination_dirs_13"] = dest_ok
    if len(dest_entries) == 0:
        errors.append("Missing [DestinationDirs] section (must specify DIRID 13)")

    # ------------------------------------------------------------------
    # 4. Forbidden legacy CoInstallers & System32\drivers hard copies
    # ------------------------------------------------------------------
    coinstaller_hits: list[str] = []
    legacy_path_hits: list[str] = []

    for sec_key, sec_orig in doc.section_names_orig.items():
        if sec_key.endswith(".coinstallers") or "coinstaller" in sec_key:
            coinstaller_hits.append(f"Section [{sec_orig}]")

    for sec_key, entries in doc.sections.items():
        sec_orig = doc.section_names_orig[sec_key]
        for ln, line in entries:
            low = line.lower()
            if "coinstallers32" in low or "wdfcoinstaller" in low:
                coinstaller_hits.append(f"[{sec_orig}] line {ln}: {line}")
            if "%12%" in low or "system32\\drivers" in low:
                legacy_path_hits.append(f"[{sec_orig}] line {ln}: {line}")
            if low.startswith("servicebinary") and "=" in line:
                _k, val = line.split("=", 1)
                if not val.strip().startswith("%13%\\"):
                    legacy_path_hits.append(
                        f"[{sec_orig}] line {ln}: ServiceBinary must use %13%\\ (got '{val.strip()}')"
                    )

    checks["no_legacy_coinstallers"] = len(coinstaller_hits) == 0
    if coinstaller_hits:
        errors.append("Forbidden legacy CoInstaller(s) found: " + "; ".join(coinstaller_hits))

    checks["no_system32_drivers_copies"] = len(legacy_path_hits) == 0
    if legacy_path_hits:
        errors.append("Legacy DIRID 12 / System32\\drivers reference(s) found: " + "; ".join(legacy_path_hits))

    # ------------------------------------------------------------------
    # 5. SourceDisksFiles / Companion DLLs / Strings cross-check
    # ------------------------------------------------------------------
    src_files_ordered = [line.split("=", 1)[0].strip() for _ln, line in doc.get_section("sourcedisksfiles") if "=" in line]
    src_files = {name.lower() for name in src_files_ordered}
    checks["source_disks_has_sys"] = spec.sys_name.lower() in src_files
    if not checks["source_disks_has_sys"]:
        errors.append(f"[SourceDisksFiles] does not list '{spec.sys_name}'")

    effective_companions: tuple[str, ...] = spec.companion_files
    if spec.optional_external:
        inf_companions = tuple(
            name for name in src_files_ordered if name.lower() != spec.sys_name.lower()
        )
        if inf_companions:
            effective_companions = inf_companions
            report["companion_files"] = list(effective_companions)

    staged_companions: list[str] = []
    if effective_companions:
        companions_ok = True
        for comp in effective_companions:
            in_inf = comp.lower() in src_files
            if not in_inf:
                if spec.optional_external:
                    warnings.append(f"[SourceDisksFiles] does not list optional companion '{comp}'")
                else:
                    companions_ok = False
                    errors.append(f"[SourceDisksFiles] missing required companion file '{comp}'")
            comp_path = resolve_companion_file(
                spec,
                comp,
                binaries_dir,
                wdk_signed_dir=wdk_signed_dir,
                extra_dirs=extra_dirs,
            )
            if comp_path is not None:
                staged_companions.append(comp)
                if comp.lower().endswith(".dll"):
                    pe_dll = inspect_pe32plus_arm64(
                        comp_path,
                        is_usermode_dll=True,
                        allow_arm64ec=comp.lower().endswith("_ec.dll"),
                    )
                    report["binaries"][f"companion:{comp}"] = pe_dll
                    if not pe_dll["valid"]:
                        companions_ok = False
                        errors.append(
                            f"Companion DLL PE32+ ARM64 verification failed for {comp} ({comp_path}): "
                            + "; ".join(pe_dll["errors"])
                        )
            else:
                if spec.optional_external:
                    warnings.append(f"Optional companion file '{comp}' not found on disk alongside {spec.name}")
                elif W11_DEV.is_dir() or binaries_dir is not None:
                    companions_ok = False
                    errors.append(f"Required companion file '{comp}' not found under {wdk_signed_dir / spec.name}")
                else:
                    warnings.append(f"External volume {W11_DEV} not mounted; skipping binary check for '{comp}'")
        checks["companion_files_valid"] = companions_ok
    report["staged_companion_files"] = staged_companions

    # Check %Token% references in [Version], [Manufacturer], [SourceDisksNames], and ARM64 Models sections
    missing_tokens: set[str] = set()
    token_sections = ["version", "manufacturer", "sourcedisksnames"] + [m.lower() for m in arm64_model_sections]
    for check_sec in token_sections:
        for _ln, line in doc.get_section(check_sec):
            for tok in re.findall(r"%([A-Za-z0-9_.\-]+)%", line):
                if tok.lower() not in strings_kv and not tok.isdigit():
                    missing_tokens.add(tok)
    if missing_tokens:
        errors.append(f"Undefined [Strings] token(s): {sorted(missing_tokens)}")
    checks["strings_tokens_resolved"] = len(missing_tokens) == 0

    # Check whether staged wdk-signed INF matches repo INF
    if not spec.optional_external:
        staged_inf = wdk_signed_dir / spec.name / inf_path.name
        if staged_inf.is_file():
            repo_sha = hashlib.sha256(inf_path.read_bytes()).hexdigest()
            staged_sha = hashlib.sha256(staged_inf.read_bytes()).hexdigest()
            if repo_sha != staged_sha:
                warnings.append(
                    f"Staged WDK INF ({staged_inf}) differs from repo INF; re-run build_wdk_parallels.py --build before WHQL packaging."
                )

    # ------------------------------------------------------------------
    # 6. PE32+ ARM64 .sys binary validation
    # ------------------------------------------------------------------
    sys_cands = resolve_sys_candidates(
        spec,
        binaries_dir,
        wdk_signed_dir=wdk_signed_dir,
        extra_dirs=extra_dirs,
    )
    pe_valid_any = False
    if not sys_cands:
        if not W11_DEV.is_dir() and binaries_dir is None:
            warnings.append(
                f"External build volume {W11_DEV} is not mounted; skipping compiled {spec.sys_name} PE check."
            )
            checks["pe32plus_arm64_sys"] = True
        else:
            warnings.append(
                f"No compiled {spec.sys_name} found under {wdk_signed_dir} or {MACOS_PE32_DIR}; run build_drivers_macos.py / build_wdk_parallels.py."
            )
            checks["pe32plus_arm64_sys"] = False
            errors.append(f"Compiled PE32+ ARM64 binary '{spec.sys_name}' not found for verification")
    else:
        pe_all_ok = True
        for tier, spath in sys_cands.items():
            pe = inspect_pe32plus_arm64(
                spath,
                is_usermode_dll=False,
                allow_zero_checksum=spec.optional_external,
            )
            if spec.optional_external and pe.get("header_checksum") == "0x00000000":
                warnings.append(
                    f"External dev binary {spath} has PE checksum 0; re-link with /RELEASE before WHQL Partner Center upload."
                )
            report["binaries"][tier] = pe
            if pe["valid"]:
                pe_valid_any = True
            else:
                pe_all_ok = False
                errors.append(f"PE32+ ARM64 verification failed for {tier} ({spath}): {'; '.join(pe['errors'])}")
        checks["pe32plus_arm64_sys"] = pe_valid_any and pe_all_ok

    report["checks"] = checks
    report["errors"] = errors
    report["warnings"] = warnings
    report["status"] = "PASS" if len(errors) == 0 else "FAIL"
    return report


def render_ddf(reports: list[dict[str, Any]], cab_name: str = "AsiWinDrivers_ARM64_Submission.cab") -> str:
    """Generate a ready-to-build Microsoft MakeCab .ddf directive file for Partner Center Attestation Signing."""
    lines: list[str] = [
        "; Auto-generated by tools/wdk_build/prepare_whql_submission.py",
        "; Build on Windows 11 ARM64 / x64 (inside WDK staging root containing per-driver folders):",
        ";   makecab.exe /f AsiWinDrivers_WHQL.ddf",
        "; Then sign the resulting CAB with your EV Code Signing certificate:",
        ";   signtool.exe sign /v /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 /sha1 <EV_THUMBPRINT> disk1\\" + cab_name,
        "",
        ".OPTION EXPLICIT",
        ".Set CabinetFileCountThreshold=0",
        ".Set FolderFileCountThreshold=0",
        ".Set FolderSizeThreshold=0",
        ".Set MaxCabinetSize=0",
        ".Set MaxDiskFileCount=0",
        ".Set MaxDiskSize=0",
        ".Set CompressionType=MSZIP",
        ".Set Cabinet=on",
        ".Set Compress=on",
        ".Set DiskDirectoryTemplate=disk1",
        f".Set CabinetNameTemplate={cab_name}",
        "",
    ]

    for rep in reports:
        name = rep["name"]
        if not rep["present"]:
            lines.append(f"; [PENDING] {name} (not present on disk when DDF was generated)")
            lines.append(f"; .Set DestinationDir={name}")
            lines.append(f"; {name}\\{name}.inf")
            lines.append(f"; {name}\\{name}.sys")
            lines.append("")
            continue
        inf_leaf = Path(rep["inf_path"]).name if rep["inf_path"] else f"{name}.inf"
        lines.append(f"; --- {name}: {rep['description']} (DriverVer={rep.get('driver_ver')}) ---")
        lines.append(f".Set DestinationDir={name}")
        lines.append(f"{name}\\{inf_leaf}")
        lines.append(f"{name}\\{name}.sys")
        for comp in rep.get("companion_files", []):
            # Emit required companion files (e.g. AppleMedia\AppleMediaMft.dll) and present optional UMDs
            if not rep.get("optional_external") or comp in rep.get("staged_companion_files", []):
                lines.append(f"{name}\\{comp}")
        lines.append("")

    return "\r\n".join(lines) + "\r\n"


def render_guide(reports: list[dict[str, Any]], ddf_name: str, cab_name: str) -> str:
    present = [r for r in reports if r["present"]]
    pending = [r for r in reports if not r["present"]]
    rows = []
    for r in reports:
        status = r["status"]
        ver = r.get("driver_ver") or "n/a"
        hwid_cnt = len(r.get("hardware_ids", []))
        warns = len(r.get("warnings", []))
        rows.append(f"| `{r['name']}` | {status} | `{ver}` | {hwid_cnt} | {warns} |")

    table = "\n".join(rows)
    pending_note = (
        "\n> Note: Pending driver(s) not yet present at audit time: "
        + ", ".join(f"`{r['name']}`" for r in pending)
        + ". Re-run `prepare_whql_submission.py --generate` once added.\n"
        if pending
        else ""
    )

    return f"""# Microsoft WHQL & Attestation Signing Submission Guide (Windows 11 ARM64)

Auto-generated by `tools/wdk_build/prepare_whql_submission.py`.

Obtaining official Microsoft Attestation / WHQL signatures allows native Windows 11 ARM64
on Apple Silicon to run with **`testsigning=off`** and **`nointegritychecks=off`**,
legally unlocking kernel-level anti-cheat games (Easy Anti-Cheat, BattlEye, etc.) and
full Windows Update driver servicing.

## 1. Pre-Submission DCH / WHQL Audit Summary ({len(present)}/{len(reports)} drivers present)

| Driver | Audit Status | DriverVer | HWIDs | Advisories |
| :--- | :--- | :--- | ---: | ---: |
{table}
{pending_note}
## 2. Prerequisites

1. **Microsoft Partner Center Hardware Program Account** enrolled with an **EV Code Signing Certificate**
   (hardware HSM / Azure Trusted Signing / DigiCert / Sectigo / GlobalSign EV token).
2. **Windows 11 ARM64 WDK (10.0.26100 or 10.0.28000)** built Release ARM64 `.sys` binaries
   (run `python3 tools/wdk_build/build_wdk_parallels.py --build` — NEVER submit Tier-A macOS stub `.sys` files!).
3. Ensure every driver's `.inf` passes `InfVerif.exe /w /v` with **0 errors** (fix any advisories before submission).

## 3. Step-by-Step Build, Validate & Pack CAB (on Windows Servicing Host)

Run inside an elevated PowerShell prompt in the folder containing the built per-driver folders (`AppleAns\\`, `AppleInput\\`, ...):

```powershell
# 1. Copy AsiWinDrivers_WHQL.ddf into your Release ARM64 WDK staging folder (e.g. C:\\AsiWinBuild\\wdk-signed)
cd C:\\AsiWinBuild\\wdk-signed

# 2. Run Microsoft InfVerif strict Windows 11 DCH check on every INF
$infverif = "C:\\Program Files (x86)\\Windows Kits\\10\\Tools\\10.0.28000.0\\x64\\infverif.exe"
Get-ChildItem -Recurse -Filter "*.inf" | ForEach-Object {{
    Write-Host "Checking $($_.FullName)..."
    & $infverif /w /v $_.FullName
    if ($LASTEXITCODE -ne 0) {{ throw "InfVerif failed on $($_.Name)" }}
}}

# 3. Remove any test-signed .cat files before packing (Partner Center generates fresh Microsoft .cat files)
Get-ChildItem -Recurse -Filter "*.cat" | Remove-Item -Force

# 4. Pack the Partner Center Attestation Submission CAB
makecab.exe /f .\\{ddf_name}

# 5. Sign the submission CAB with your EV Code Signing Certificate (SHA-256 + RFC3161 timestamp)
signtool.exe sign /v /fd SHA256 `
    /tr http://timestamp.digicert.com /td SHA256 `
    /sha1 "<YOUR_EV_CERT_THUMBPRINT>" `
    .\\disk1\\{cab_name}

# 6. Verify CAB signature before upload
signtool.exe verify /v /pa .\\disk1\\{cab_name}
```

## 4. Upload to Microsoft Partner Center (Attestation Signing)

1. Sign in to **Microsoft Partner Center -> Hardware -> Drivers -> Create new hardware submission**.
2. Upload `disk1\\{cab_name}` and select target OS signatures:
   - **Windows 11, version 22H2 / 23H2 / 24H2 / 25H2 (ARM64)** (Client).
3. Submit for **Attestation Signing** (typically completes in 5–15 minutes).
   - *Optional full WHQL*: Run HLK (Windows Hardware Lab Kit) playlists for Storage/HID/WDDM/Audio/WLAN
     and submit the `.hlkx` package instead of raw `.cab` to also publish on Windows Update.
4. Download the **Microsoft-signed driver package ZIP** from Partner Center (contains Microsoft-countersigned `.sys` + `.cat` + `.inf`).

## 5. Deploy WHQL-Signed Drivers & Disable Test-Signing (`testsigning=off`)

Once the Microsoft-signed packages are extracted to `C:\\AsiWinBuild\\whql-signed`:

```powershell
# Offline staging onto external USB-C / NVMe Windows volume:
powershell.exe -ExecutionPolicy Bypass -File .\\stage_l4_drivers.ps1 `
    -TargetMode UsbVolume `
    -BcdStore "S:\\EFI\\Microsoft\\Boot\\BCD" `
    -TargetRoot "W:\\" `
    -DriversDir "C:\\AsiWinBuild\\whql-signed" `
    -WhqlSigned

# OR inside live Windows 11 ARM64 after updating drivers via pnputil /add-driver ... /install:
powershell.exe -ExecutionPolicy Bypass -File .\\harden_windows_update.ps1 -Online -WhqlSigned
```

Reboot once — `bcdedit /enum {{current}}` will show `hypervisorlaunchtype Off` and `testsigning` disabled,
with all Apple Silicon kernel drivers loaded under Microsoft's production signing root!
"""


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Microsoft WHQL / Attestation Signing DCH Auditor & MakeCab Packager."
    )
    parser.add_argument(
        "--audit",
        action="store_true",
        help="Audit all 10 canonical Apple Silicon driver packages against Win11 DCH/WHQL rules.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Audit all drivers and preview MakeCab .ddf contents without writing output files.",
    )
    parser.add_argument(
        "--generate",
        action="store_true",
        help="Generate MakeCab .ddf manifest, Partner Center signing guide, and JSON report.",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=DEFAULT_OUT_DIR,
        help=f"Output directory for generated WHQL submission files (default: {DEFAULT_OUT_DIR}).",
    )
    parser.add_argument(
        "--binaries-dir",
        type=Path,
        default=None,
        help="Optional override directory containing compiled .sys/.dll binaries.",
    )
    parser.add_argument(
        "--wdk-signed-dir",
        type=Path,
        default=WDK_SIGNED_DIR,
        help=f"WDK signed staging directory (default: {WDK_SIGNED_DIR}, or $ASIWIN_WDK_SIGNED_DIR).",
    )
    parser.add_argument(
        "--include-wddm",
        action="store_true",
        help="Also audit & include optional external Borealis AppleAgxWddm package when present.",
    )
    parser.add_argument(
        "--wddm-dir",
        type=Path,
        default=None,
        help="Explicit directory containing external AppleAgxWddm.inf / AppleAgxWddm.sys (implies --include-wddm).",
    )
    parser.add_argument(
        "--require-all",
        action="store_true",
        help="Fail if any canonical driver is not present on disk.",
    )
    parser.add_argument(
        "--strict-warnings",
        action="store_true",
        help="Treat DCH/InfVerif advisories (warnings) as audit failures.",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print structured JSON audit output to stdout.",
    )

    args = parser.parse_args(argv)
    if args.wddm_dir is not None:
        args.include_wddm = True
    if not (args.audit or args.generate or args.dry_run):
        args.audit = True

    specs: list[DriverSpec] = list(CANONICAL_DRIVERS)
    if args.include_wddm:
        specs.append(OPTIONAL_WDDM_DRIVER)

    reports = [
        audit_driver(
            spec,
            binaries_dir=args.binaries_dir,
            wdk_signed_dir=args.wdk_signed_dir,
            external_dir_override=args.wddm_dir if spec.optional_external else None,
        )
        for spec in specs
    ]

    present = [r for r in reports if r["present"]]
    passed = [r for r in present if r["status"] == "PASS"]
    failed = [r for r in present if r["status"] == "FAIL"]
    missing = [r for r in reports if not r["present"] and not r.get("optional_external")]
    total_warnings = sum(len(r["warnings"]) for r in present)

    overall_ok = (
        len(present) > 0
        and len(failed) == 0
        and (not args.require_all or len(missing) == 0)
        and (not args.strict_warnings or total_warnings == 0)
    )

    summary = {
        "schema_version": 2,
        "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "target_arch_decoration": REQUIRED_ARCH_DECORATION,
        "canonical_driver_count": len(CANONICAL_DRIVERS),
        "audited_driver_count": len(specs),
        "present_count": len(present),
        "passed_count": len(passed),
        "failed_count": len(failed),
        "missing_count": len(missing),
        "present_warnings_count": total_warnings,
        "all_passed": overall_ok,
        "drivers": reports,
    }

    ddf_name = "AsiWinDrivers_WHQL.ddf"
    cab_name = "AsiWinDrivers_ARM64_Submission.cab"
    ddf_text = render_ddf(reports, cab_name=cab_name)

    if args.generate and not args.dry_run:
        out_dir: Path = args.out_dir
        out_dir.mkdir(parents=True, exist_ok=True)
        ddf_path = out_dir / ddf_name
        guide_path = out_dir / "WHQL_ATTESTATION_GUIDE.md"
        report_path = out_dir / "whql_audit_report.json"

        ddf_path.write_text(ddf_text, encoding="utf-8")
        guide_path.write_text(render_guide(reports, ddf_name=ddf_name, cab_name=cab_name), encoding="utf-8")
        report_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        if not args.json:
            print(f"[OK] Generated MakeCab DDF  : {ddf_path}")
            print(f"[OK] Generated Signing Guide: {guide_path}")
            print(f"[OK] Generated Audit JSON   : {report_path}")
            print()

    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print("=== Microsoft WHQL / Attestation Signing & Win11 DCH Driver Audit ===")
        print(f"Target Decoration : {REQUIRED_ARCH_DECORATION} | DIRID 13 (Run-from-DriverStore) | PnpLockdown=1")
        print(
            f"Drivers Audited   : {len(present)}/{len(specs)} present "
            f"({len(passed)} PASS, {len(failed)} FAIL, {len(missing)} PENDING)"
        )
        print()
        for r in reports:
            bins = ", ".join(
                f"{tier}:{info['machine']}" for tier, info in r["binaries"].items()
            ) or "none"
            tag = r["status"]
            comp_str = f" | companions={','.join(r['staged_companion_files'])}" if r.get("staged_companion_files") else ""
            print(
                f"  [{tag:11s}] {r['name']:12s} | ver={str(r.get('driver_ver') or 'n/a'):20s} | "
                f"hwids={len(r['hardware_ids']):2d} | bins={bins}{comp_str}"
            )
            for err in r["errors"]:
                print(f"      ERROR   : {err}")
            for warn in r["warnings"]:
                print(f"      ADVISORY: {warn}")
        if args.dry_run:
            ddf_entries = [ln for ln in ddf_text.splitlines() if ln and not ln.startswith((";", "."))]
            print()
            print(f"[DRY-RUN] Would package {len(ddf_entries)} file entries into {ddf_name} -> {cab_name}:")
            for entry in ddf_entries:
                print(f"  + {entry}")
        print()
        print(f"Overall WHQL/DCH Audit: {'PASS' if overall_ok else 'FAIL'} (errors={sum(len(r['errors']) for r in present)}, advisories={total_warnings})")

    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())

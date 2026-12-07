#!/usr/bin/env python3
"""
m2_extract_and_stage.py — Turnkey Read-Only macOS M2 (Mac14,2 / J413) Firmware Collector & Stager.

Designed to be run directly on the target Apple Silicon MacBook Air M2 (Mac14,2 / J413)
in macOS right before installing Windows 11 ARM64.

STRICT SAFETY INVARIANTS:
  - STRICTLY READ-ONLY on macOS system locations: NEVER writes to /usr, /System,
    /Preboot, /System/Volumes/Preboot, /Library, /dev, /Volumes/w11-dev/images, or source/.
  - Refuses unsafe output directories (/, /System, /Preboot, source/, $HOME, symlinks).
  - Pure Python 3 standard library (zero third-party dependencies).
  - Supports --dry-run to preview discovery and SHA-256 digests without writing anything.

Output staging layout (<out_dir>/):
  brcm/
    brcmfmac4387c2-pcie.trx       (Wi-Fi firmware for AppleWlanBt.sys)
    brcmfmac4387c2-pcie.bin       (Wi-Fi firmware alias for AppleWlanBt.sys)
    brcmfmac4387c2-pcie.txt       (Wi-Fi NVRAM calibration)
    brcmfmac4387c2-pcie.clmb      (Wi-Fi CLM regulatory blob)
    brcmfmac4387c2-pcie.txcb      (Wi-Fi TxCap blob)
    brcmbt4387c2-pcie.{bin,hcd,ptb} (Bluetooth patchram/PTB blobs, when found)
    raw/                          (Original macOS filenames for reference)
  AppleFirmware/
    brcmfmac4387c2-pcie.trx       (Fallback path checked by AppleWlanBt.sys)
    brcmfmac4387c2-pcie.txt       (Fallback NVRAM path checked by AppleWlanBt.sys)
    isp/
      isp-fw.bin                  (AppleISP camera firmware for AppleCamera.sys, when found)
      isp-setfile-j413.bin        (AppleISP J413 sensor calibration setfile, when found)
      raw/                        (Original AppleISP blobs)
  manifest.json                   (SHA-256 manifest & Windows target map)
  Install-M2Firmware.ps1          (1-command elevated Windows 11 ARM64 installer)
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import platform
import re
import shutil
import stat
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

# Pure stdlib collector; never loads m1n1 modules (guard kept for repository-wide consistency).
assert "m1n1.setup" not in sys.modules, "SAFETY: m1n1.setup banned"
assert "m1n1.hw.pmu" not in sys.modules, "SAFETY: m1n1.hw.pmu banned"

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_OUT_DIR = Path("/tmp/asiwin-m2-firmware-stage")

# Strictly READ-ONLY macOS firmware search locations
DEFAULT_SEARCH_ROOTS: tuple[Path, ...] = (
    Path("/usr/share/firmware/wifi"),
    Path("/usr/share/firmware/bluetooth"),
    Path("/System/Volumes/Preboot"),
    Path("/Library/Preferences"),
)

# Extensions we collect (strict allowlist)
WIFI_BT_EXTENSIONS = {".trx", ".bin", ".txt", ".clmb", ".txcb", ".hcd", ".ptb"}
ISP_EXTENSIONS = {".im4p", ".bin", ".setfile", ".fw", ".dat", ".cal"}

# Default M2 Air (Mac14,2 / J413) Broadcom 4387c2 board codename
DEFAULT_M2_CODENAME = "maldives"

# Directories to prune when walking /System/Volumes/Preboot so scan stays fast & safe
PREBOOT_PRUNE_DIRS = {
    "cryptex",
    "cryptex1",
    "system",
    "var",
    "private",
    "sbin",
    "bin",
    "lib",
    "libexec",
    "include",
    "share",
}

FORBIDDEN_EXACT_DIRS = (
    Path("/"),
    Path("/Volumes"),
    Path("/private"),
    Path("/var"),
    Path("/tmp"),
    Path("/private/tmp"),
)

FORBIDDEN_PREFIX_DIRS = (
    Path("/System"),
    Path("/Preboot"),
    Path("/Volumes/Preboot"),
    Path("/System/Volumes/Preboot"),
    Path("/Volumes/w11-dev/images"),
    Path("/usr"),
    Path("/bin"),
    Path("/sbin"),
    Path("/etc"),
    Path("/private/etc"),
    Path("/Library"),
    Path("/dev"),
)


class UnsafeOutputError(ValueError):
    """Raised when the requested staging output path violates safety invariants."""


@dataclass(frozen=True)
class DiscoveredBlob:
    kind: str  # wifi_trx | wifi_bin | wifi_txt | wifi_clmb | wifi_txcb | bt_fw | bt_ptb | isp_fw | isp_setfile
    source_path: Path
    size_bytes: int
    score: int
    reason: str


def _is_relative_to(child: Path, parent: Path) -> bool:
    try:
        child.relative_to(parent)
        return True
    except ValueError:
        return False


def assert_safe_output_dir(out_dir: Path | str) -> Path:
    """Strictly refuse /, /System, /Preboot, source/, $HOME, protected OS dirs, and symlinks."""
    raw_str = str(out_dir).strip()
    if not raw_str:
        raise UnsafeOutputError("REFUSED: empty output directory path")
    if "\x00" in raw_str:
        raise UnsafeOutputError("REFUSED: NUL byte in output directory path")

    p = Path(raw_str).expanduser()

    # 1. Refuse symlinks (check both lexical path and expanded path)
    if os.path.islink(raw_str) or os.path.islink(str(p)) or p.is_symlink():
        raise UnsafeOutputError(f"REFUSED: output directory '{out_dir}' is a symlink")

    # Also check if any existing ancestor is a symlink pointing into forbidden space
    norm_raw = os.path.normpath(raw_str)
    norm_exp = os.path.normpath(str(p))

    # 2. Refuse relative or absolute `source/` directory references
    raw_parts = Path(norm_raw).parts
    if raw_parts and raw_parts[0] == "source":
        raise UnsafeOutputError(
            f"REFUSED: output directory '{out_dir}' targets read-only 'source/' tree"
        )

    # 3. Lexical prefix checks (catches /Preboot or /System even if non-existent)
    for check_str in (norm_raw, norm_exp):
        check_p = Path(check_str)
        if check_p in FORBIDDEN_EXACT_DIRS:
            raise UnsafeOutputError(f"REFUSED: unsafe output directory root '{out_dir}'")
        for pref in FORBIDDEN_PREFIX_DIRS:
            if _is_relative_to(check_p, pref):
                raise UnsafeOutputError(
                    f"REFUSED: output directory '{out_dir}' is inside protected path '{pref}'"
                )

    # 4. Resolved path checks (catches symlinked parents, firmlinks, $HOME, repo source/)
    resolved = p.resolve(strict=False)
    home_resolved = Path.home().resolve(strict=False)
    if resolved == home_resolved:
        raise UnsafeOutputError(
            f"REFUSED: output directory '{out_dir}' resolves directly to $HOME ('{home_resolved}')"
        )
    if resolved in FORBIDDEN_EXACT_DIRS:
        raise UnsafeOutputError(f"REFUSED: unsafe resolved output directory root '{resolved}'")

    # Protect repo's read-only source/ directory and cwd's source/ directory
    for src_root in (REPO_ROOT / "source", Path.cwd() / "source"):
        src_resolved = src_root.resolve(strict=False)
        if _is_relative_to(resolved, src_resolved):
            raise UnsafeOutputError(
                f"REFUSED: output directory '{resolved}' is inside protected read-only '{src_resolved}'"
            )

    for pref in FORBIDDEN_PREFIX_DIRS:
        if _is_relative_to(resolved, pref) or _is_relative_to(resolved, pref.resolve(strict=False)):
            raise UnsafeOutputError(
                f"REFUSED: output directory '{resolved}' resolves inside protected path '{pref}'"
            )

    # 5. Refuse if target already exists as a non-directory (regular file, device, fifo)
    if p.exists():
        st = p.lstat()
        if stat.S_ISLNK(st.st_mode):
            raise UnsafeOutputError(f"REFUSED: output directory '{out_dir}' is a symlink")
        if not stat.S_ISDIR(st.st_mode):
            raise UnsafeOutputError(f"REFUSED: output path '{out_dir}' exists and is not a directory")

    return resolved


def _run_readonly(cmd: list[str], timeout: int = 8) -> str:
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=False)
        return res.stdout if res.returncode == 0 else ""
    except Exception:
        return ""


def probe_host_info() -> dict[str, str]:
    """Read-only probe of local macOS host model and J413/4387c2 Wi-Fi board metadata."""
    info: dict[str, str] = {
        "os": platform.system(),
        "os_release": platform.release(),
        "machine": platform.machine(),
        "hw_model": "unknown",
        "detected_wlan_codename": "",
        "detected_antenna_sku": "",
    }
    if platform.system() != "Darwin":
        return info

    model = _run_readonly(["sysctl", "-n", "hw.model"]).strip()
    if model:
        info["hw_model"] = model

    wlan_dt = _run_readonly(["ioreg", "-p", "IODeviceTree", "-r", "-n", "wlan", "-l"])
    if wlan_dt:
        m_compat = re.search(r'"compatible"\s*=\s*<([^>]+)>', wlan_dt)
        if m_compat:
            # Look for apple,<codename> token if present
            for tok in re.findall(r'"([^"]+)"', m_compat.group(1)):
                low = tok.lower()
                for cand in ("maldives", "hokkaido", "madagascar", "okinawa", "snake"):
                    if cand in low:
                        info["detected_wlan_codename"] = cand
                        break
        m_sku = re.search(r'"wifi-antenna-sku-info"\s*=\s*<([0-9a-fA-F]+)>', wlan_dt)
        if m_sku:
            try:
                raw = bytes.fromhex(m_sku.group(1))
                found = re.findall(rb"[A-Z][0-9A-Z]", raw)
                if found:
                    info["detected_antenna_sku"] = found[0].decode("ascii")
            except ValueError:
                pass
    return info


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _safe_walk(root: Path, *, max_depth: int, prune_names: set[str] | None = None) -> list[Path]:
    """Read-only bounded directory walk; never follows symlinks and silently skips unreadable entries."""
    files: list[Path] = []
    if not root.exists() or not root.is_dir():
        return files

    root_depth = len(root.parts)

    def _onerror(_err: OSError) -> None:
        return None

    for dirpath, dirnames, filenames in os.walk(root, followlinks=False, onerror=_onerror):
        cur = Path(dirpath)
        depth = len(cur.parts) - root_depth
        if depth >= max_depth:
            dirnames[:] = []
        elif prune_names:
            dirnames[:] = [
                d
                for d in dirnames
                if d.lower() not in prune_names and not os.path.islink(os.path.join(dirpath, d))
            ]
        else:
            dirnames[:] = [d for d in dirnames if not os.path.islink(os.path.join(dirpath, d))]

        for fname in sorted(filenames):
            fpath = cur / fname
            try:
                st = fpath.lstat()
            except OSError:
                continue
            if stat.S_ISREG(st.st_mode):
                files.append(fpath)
    return files


def _classify_blob(path: Path, codename: str, antenna_sku: str) -> DiscoveredBlob | None:
    """Classify a candidate file as an M2 bcm4387c2 Wi-Fi/BT blob or AppleISP camera blob."""
    ext = path.suffix.lower()
    name = path.name
    low_name = name.lower()
    low_full = str(path).lower()
    codename_l = codename.lower()
    sku_l = antenna_sku.lower()

    try:
        size = path.stat().st_size
    except OSError:
        return None
    if size <= 0:
        return None

    # --- 1. AppleISP camera firmware / setfile blobs ---
    is_isp_dir = any(tok in low_full for tok in ("isp_bni", "appleisp", "/isp/", "\\isp\\"))
    is_isp_name = any(
        tok in low_name
        for tok in ("appleisp", "isp-fw", "isp_fw", "isp-setfile", "setfile", "adc-nyx", "adc-j413", "isp_j413")
    )
    if ext in ISP_EXTENSIONS and (is_isp_dir or is_isp_name):
        # Skip unrelated DisplayPort converter "mcdp29xx/isp" if encountered
        if "mcdp29xx" in low_full:
            return None
        if "setfile" in low_name or ext == ".setfile" or "cal" in low_name:
            score = 50
            if "j413" in low_name or "t8112" in low_name:
                score += 40
            if "isp" in low_name or is_isp_dir:
                score += 10
            return DiscoveredBlob("isp_setfile", path, size, score, "AppleISP camera setfile")
        if ext in (".im4p", ".bin", ".fw"):
            score = 50
            if "j413" in low_name or "t8112" in low_name:
                score += 40
            if "isp_bni" in low_full:
                score += 20
            if ext == ".im4p":
                score += 10
            return DiscoveredBlob("isp_fw", path, size, score, "AppleISP camera firmware")

    # --- 2. Broadcom BCM4387C2 Wi-Fi & Bluetooth blobs ---
    if ext not in WIFI_BT_EXTENSIONS:
        return None

    is_4387c2 = (
        "4387__s-c2" in low_full
        or "4387c2" in low_name
        or "4387c2" in low_full
        or ("4387" in low_full and ("c2" in low_full or codename_l in low_name))
    )
    if not is_4387c2:
        return None

    is_bt = (
        "/bluetooth/" in low_full
        or "brcmbt" in low_name
        or low_name.startswith("bcm4387c2")
        or ext in (".hcd", ".ptb")
    )
    if is_bt:
        score = 40
        if codename_l in low_name:
            score += 40
        if "j413" in low_name:
            score += 30
        if "os_" in low_name or "macos" in low_name:
            score += 10
        if ext == ".ptb":
            return DiscoveredBlob("bt_ptb", path, size, score, "BCM4387C2 Bluetooth PTB")
        if ext in (".hcd", ".bin"):
            if ext == ".hcd":
                score += 5
            return DiscoveredBlob("bt_fw", path, size, score, "BCM4387C2 Bluetooth firmware")
        return None

    # Wi-Fi blobs (4387c2)
    score = 30
    if codename_l in low_name:
        score += 50
    if "j413" in low_name:
        score += 40
    if sku_l and f"-{sku_l}" in low_name:
        score += 15
    elif f"{codename_l}{ext}" == low_name:
        # Exact base board blob (e.g., maldives.trx) preferred over arbitrary regional SKU when SKU unknown
        score += 12
    if "brcmfmac4387c2" in low_name:
        score += 25

    if ext == ".trx":
        return DiscoveredBlob("wifi_trx", path, size, score, "BCM4387C2 Wi-Fi TRX firmware")
    if ext == ".bin":
        return DiscoveredBlob("wifi_bin", path, size, score, "BCM4387C2 Wi-Fi BIN firmware")
    if ext == ".txt":
        return DiscoveredBlob("wifi_txt", path, size, score, "BCM4387C2 Wi-Fi NVRAM calibration")
    if ext == ".clmb":
        return DiscoveredBlob("wifi_clmb", path, size, score, "BCM4387C2 Wi-Fi CLM blob")
    if ext == ".txcb":
        return DiscoveredBlob("wifi_txcb", path, size, score, "BCM4387C2 Wi-Fi TxCap blob")
    return None


def discover_m2_firmware(
    search_roots: list[Path] | tuple[Path, ...] = DEFAULT_SEARCH_ROOTS,
    *,
    codename: str = DEFAULT_M2_CODENAME,
    antenna_sku: str = "",
) -> dict[str, list[DiscoveredBlob]]:
    """Read-only scan of macOS firmware locations returning ranked candidates per category."""
    by_kind: dict[str, list[DiscoveredBlob]] = {
        "wifi_trx": [],
        "wifi_bin": [],
        "wifi_txt": [],
        "wifi_clmb": [],
        "wifi_txcb": [],
        "bt_fw": [],
        "bt_ptb": [],
        "isp_fw": [],
        "isp_setfile": [],
    }
    seen_paths: set[Path] = set()

    for root in search_roots:
        if not root.exists() or not root.is_dir():
            continue
        low_root = str(root).lower()
        if "preboot" in low_root:
            files = _safe_walk(root, max_depth=5, prune_names=PREBOOT_PRUNE_DIRS)
        elif "preferences" in low_root:
            files = _safe_walk(root, max_depth=2)
        else:
            files = _safe_walk(root, max_depth=3)

        for fpath in files:
            if fpath in seen_paths:
                continue
            seen_paths.add(fpath)
            blob = _classify_blob(fpath, codename=codename, antenna_sku=antenna_sku)
            if blob is not None:
                by_kind[blob.kind].append(blob)

    for kind in by_kind:
        by_kind[kind].sort(key=lambda b: (-b.score, b.source_path.name))
    return by_kind


INSTALL_M2_FIRMWARE_PS1 = r'''<#
.SYNOPSIS
    1-Command M2 (Mac14,2 / J413) Firmware Installer for Native Windows 11 ARM64.

.DESCRIPTION
    Deploys the staged macOS Broadcom BCM4387C2 Wi-Fi/Bluetooth blobs (`brcm\`) and
    AppleFirmware (`AppleFirmware\`, including `AppleFirmware\isp\`) collected by
    `bringup/m2_extract_and_stage.py` into the target Windows 11 installation, and
    verifies SHA-256 digests against `manifest.json`.

.EXAMPLE
    # Install onto the running Windows 11 ARM64 OS (run in elevated PowerShell):
    powershell.exe -ExecutionPolicy Bypass -File .\Install-M2Firmware.ps1

.EXAMPLE
    # Stage offline onto a mounted Windows 11 ARM64 volume at W:\Windows:
    powershell.exe -ExecutionPolicy Bypass -File .\Install-M2Firmware.ps1 -WindowsRoot "W:\Windows"
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [Parameter(Mandatory = $false)]
    [string]$WindowsRoot = $env:SystemRoot,

    [Parameter(Mandatory = $false)]
    [switch]$SkipVerify
)

$ErrorActionPreference = "Stop"

function Normalize-RootPath([string]$Path) {
    $trimmed = $Path.TrimEnd('\', '/')
    if ($trimmed -match '^[A-Za-z]:$') {
        return "$trimmed\"
    }
    return $trimmed
}

if (-not $WindowsRoot) {
    $WindowsRoot = "C:\Windows"
}
$WindowsRoot = Normalize-RootPath $WindowsRoot
if (-not (Test-Path -LiteralPath (Join-Path $WindowsRoot "System32"))) {
    $altWin = Join-Path $WindowsRoot "Windows"
    if (Test-Path -LiteralPath (Join-Path $altWin "System32")) {
        $WindowsRoot = $altWin
    } else {
        throw "Could not locate System32 under '$WindowsRoot'. Pass -WindowsRoot 'C:\Windows' or 'W:\Windows'."
    }
}

$stageRoot = $PSScriptRoot
$brcmSrc = Join-Path $stageRoot "brcm"
$appleFwSrc = Join-Path $stageRoot "AppleFirmware"
$manifestPath = Join-Path $stageRoot "manifest.json"

$driversRoot = Join-Path $WindowsRoot "System32\drivers"
$brcmDst = Join-Path $driversRoot "brcm"
$appleFwDst = Join-Path $driversRoot "AppleFirmware"
$wlanLegacyDst = Join-Path $driversRoot "AppleWlanBt\firmware"

Write-Host "[AsiWin-M2-FW] Staging root : $stageRoot" -ForegroundColor Cyan
Write-Host "[AsiWin-M2-FW] Target OS    : $WindowsRoot" -ForegroundColor Cyan

if (-not $SkipVerify -and (Test-Path -LiteralPath $manifestPath)) {
    Write-Host "[AsiWin-M2-FW] Verifying staged files against manifest.json..." -ForegroundColor Cyan
    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    $verified = 0
    foreach ($entry in $manifest.staged_files) {
        $localFile = Join-Path $stageRoot ($entry.staged_relpath -replace '/', '\')
        if (-not (Test-Path -LiteralPath $localFile)) {
            throw "Missing staged file listed in manifest.json: $localFile"
        }
        $actual = (Get-FileHash -LiteralPath $localFile -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actual -ne $entry.sha256.ToLowerInvariant()) {
            throw "SHA-256 mismatch for $($entry.staged_relpath): got $actual, expected $($entry.sha256)"
        }
        $verified++
    }
    Write-Host "[AsiWin-M2-FW] Verified $verified staged file(s) (SHA-256 OK)." -ForegroundColor Green
}

function Copy-StageTree([string]$SrcDir, [string]$DstDir, [string]$Label) {
    if (-not (Test-Path -LiteralPath $SrcDir)) {
        Write-Warning "Skipping $Label (not present in stage: $SrcDir)"
        return
    }
    Write-Host "[AsiWin-M2-FW] Installing $Label -> $DstDir" -ForegroundColor Cyan
    if (-not $WhatIfPreference) {
        New-Item -ItemType Directory -Path $DstDir -Force | Out-Null
        Copy-Item -Path (Join-Path $SrcDir "*") -Destination $DstDir -Recurse -Force
    }
}

Copy-StageTree -SrcDir $brcmSrc -DstDir $brcmDst -Label "Broadcom brcm/ Wi-Fi+BT firmware"
Copy-StageTree -SrcDir $appleFwSrc -DstDir $appleFwDst -Label "AppleFirmware/ (Wi-Fi fallback + ISP camera)"
Copy-StageTree -SrcDir $brcmSrc -DstDir $wlanLegacyDst -Label "AppleWlanBt/firmware/ mirror"

Write-Host "[AsiWin-M2-FW] M2 firmware installation COMPLETE. Reboot or restart AppleWlanBt / AppleCamera in Device Manager." -ForegroundColor Green
'''


def build_stage_plan(
    discovered: dict[str, list[DiscoveredBlob]],
) -> tuple[list[dict[str, Any]], list[str]]:
    """Build deterministic copy plan into `brcm/` and `AppleFirmware/` ready-to-drop Windows layout."""
    plan: list[dict[str, Any]] = []
    missing_optional: list[str] = []

    def add_copy(category: str, blob: DiscoveredBlob, relpath: str, role: str) -> None:
        plan.append(
            {
                "category": category,
                "role": role,
                "source_path": str(blob.source_path),
                "staged_relpath": relpath,
                "size_bytes": blob.size_bytes,
                "reason": blob.reason,
            }
        )

    # 1. Wi-Fi primary firmware (.trx preferred, else .bin)
    wifi_fw = (discovered["wifi_trx"] or discovered["wifi_bin"])
    if wifi_fw:
        primary_fw = wifi_fw[0]
        add_copy("wifi", primary_fw, "brcm/brcmfmac4387c2-pcie.trx", "AppleWlanBt primary TRX firmware")
        add_copy("wifi", primary_fw, "brcm/brcmfmac4387c2-pcie.bin", "AppleWlanBt primary BIN alias")
        add_copy(
            "wifi",
            primary_fw,
            "AppleFirmware/brcmfmac4387c2-pcie.trx",
            "AppleWlanBt AppleFirmware fallback TRX",
        )
        add_copy("wifi_raw", primary_fw, f"brcm/raw/{primary_fw.source_path.name}", "Original macOS Wi-Fi firmware")
    else:
        missing_optional.append("brcmfmac4387c2-pcie.trx/.bin (not found in search roots)")

    # 2. Wi-Fi NVRAM (.txt)
    if discovered["wifi_txt"]:
        nv = discovered["wifi_txt"][0]
        add_copy("wifi", nv, "brcm/brcmfmac4387c2-pcie.txt", "AppleWlanBt NVRAM calibration")
        add_copy("wifi", nv, "AppleFirmware/brcmfmac4387c2-pcie.txt", "AppleWlanBt AppleFirmware fallback NVRAM")
        add_copy("wifi_raw", nv, f"brcm/raw/{nv.source_path.name}", "Original macOS Wi-Fi NVRAM")
    else:
        missing_optional.append("brcmfmac4387c2-pcie.txt (not found in search roots)")

    # 3. Wi-Fi CLM (.clmb) & TxCap (.txcb)
    if discovered["wifi_clmb"]:
        clm = discovered["wifi_clmb"][0]
        add_copy("wifi", clm, "brcm/brcmfmac4387c2-pcie.clmb", "AppleWlanBt CLM regulatory blob")
        add_copy("wifi_raw", clm, f"brcm/raw/{clm.source_path.name}", "Original macOS Wi-Fi CLM")
    else:
        missing_optional.append("brcmfmac4387c2-pcie.clmb (not found in search roots)")

    if discovered["wifi_txcb"]:
        txc = discovered["wifi_txcb"][0]
        add_copy("wifi", txc, "brcm/brcmfmac4387c2-pcie.txcb", "AppleWlanBt TxCap regulatory blob")
        add_copy("wifi_raw", txc, f"brcm/raw/{txc.source_path.name}", "Original macOS Wi-Fi TxCap")
    else:
        missing_optional.append("brcmfmac4387c2-pcie.txcb (not found in search roots)")

    # 4. Bluetooth patchram (.hcd/.bin) & PTB (.ptb)
    if discovered["bt_fw"]:
        bt = discovered["bt_fw"][0]
        bt_ext = ".hcd" if bt.source_path.suffix.lower() == ".hcd" else ".bin"
        add_copy("bluetooth", bt, f"brcm/brcmbt4387c2-pcie{bt_ext}", "AppleWlanBt Bluetooth firmware")
        add_copy("bluetooth_raw", bt, f"brcm/raw/{bt.source_path.name}", "Original macOS Bluetooth firmware")
    else:
        missing_optional.append("brcmbt4387c2-pcie.hcd/.bin (not found in search roots)")

    if discovered["bt_ptb"]:
        ptb = discovered["bt_ptb"][0]
        add_copy("bluetooth", ptb, "brcm/brcmbt4387c2-pcie.ptb", "AppleWlanBt Bluetooth PTB config")
        add_copy("bluetooth_raw", ptb, f"brcm/raw/{ptb.source_path.name}", "Original macOS Bluetooth PTB")

    # 5. AppleISP camera firmware & J413 setfile
    if discovered["isp_fw"]:
        isp = discovered["isp_fw"][0]
        add_copy("camera_isp", isp, "AppleFirmware/isp/isp-fw.bin", "AppleCamera ISP firmware blob")
        add_copy(
            "camera_isp_raw",
            isp,
            f"AppleFirmware/isp/raw/{isp.source_path.name}",
            "Original macOS AppleISP firmware",
        )
    else:
        missing_optional.append("AppleFirmware/isp/isp-fw.bin (no AppleISP blob accessible on host)")

    if discovered["isp_setfile"]:
        sf = discovered["isp_setfile"][0]
        add_copy(
            "camera_isp",
            sf,
            "AppleFirmware/isp/isp-setfile-j413.bin",
            "AppleCamera J413 sensor calibration setfile",
        )
        add_copy(
            "camera_isp_raw",
            sf,
            f"AppleFirmware/isp/raw/{sf.source_path.name}",
            "Original macOS AppleISP setfile",
        )
    else:
        missing_optional.append(
            "AppleFirmware/isp/isp-setfile-j413.bin (optional; macOS may seal setfiles in kernelcache/Preboot)"
        )

    return plan, missing_optional


def collect_and_stage(
    out_dir: Path | str,
    *,
    dry_run: bool = False,
    search_roots: list[Path] | tuple[Path, ...] = DEFAULT_SEARCH_ROOTS,
    codename: str | None = None,
) -> dict[str, Any]:
    """Run read-only discovery and stage M2 firmware pack (writes nothing when dry_run=True)."""
    safe_out = assert_safe_output_dir(out_dir)
    host = probe_host_info()
    target_codename = (codename or host.get("detected_wlan_codename") or DEFAULT_M2_CODENAME).strip().lower()
    antenna_sku = host.get("detected_antenna_sku", "")

    discovered = discover_m2_firmware(
        search_roots=search_roots,
        codename=target_codename,
        antenna_sku=antenna_sku,
    )
    plan, missing_optional = build_stage_plan(discovered)

    # Deduplicate hashing by source_path so repeated copies (e.g. .trx -> .bin alias) hash once
    hash_cache: dict[str, str] = {}
    staged_entries: list[dict[str, Any]] = []
    for item in plan:
        src = item["source_path"]
        if src not in hash_cache:
            hash_cache[src] = sha256_file(Path(src))
        entry = dict(item)
        entry["sha256"] = hash_cache[src]
        staged_entries.append(entry)

    manifest: dict[str, Any] = {
        "schema": "asiwin.m2-firmware-stage/1",
        "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
        "dry_run": dry_run,
        "read_only_macos": True,
        "target_hardware": "Apple MacBook Air M2 (Mac14,2 / J413 / T8112)",
        "host": host,
        "wlan_codename": target_codename,
        "output_dir": str(safe_out),
        "search_roots": [str(r) for r in search_roots],
        "discovered_counts": {k: len(v) for k, v in discovered.items()},
        "staged_count": len(staged_entries),
        "staged_files": staged_entries,
        "missing_optional": missing_optional,
        "windows_install_targets": {
            "brcm": r"C:\Windows\System32\drivers\brcm",
            "AppleFirmware": r"C:\Windows\System32\drivers\AppleFirmware",
            "AppleFirmware_isp": r"C:\Windows\System32\drivers\AppleFirmware\isp",
            "AppleWlanBt_legacy": r"C:\Windows\System32\drivers\AppleWlanBt\firmware",
        },
        "installer_script": "Install-M2Firmware.ps1",
    }

    if not dry_run:
        safe_out.mkdir(parents=True, exist_ok=True)
        (safe_out / "brcm").mkdir(parents=True, exist_ok=True)
        (safe_out / "AppleFirmware" / "isp").mkdir(parents=True, exist_ok=True)
        for entry in staged_entries:
            dst = safe_out / entry["staged_relpath"]
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(entry["source_path"], dst)
        (safe_out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        (safe_out / "Install-M2Firmware.ps1").write_text(INSTALL_M2_FIRMWARE_PS1, encoding="utf-8")

    return manifest


def format_report(manifest: dict[str, Any]) -> str:
    mode = "DRY-RUN (no files written)" if manifest["dry_run"] else "STAGED"
    lines = [
        f"=== AsiWin M2 (Mac14,2 / J413) Read-Only Firmware Collector [{mode}] ===",
        f"  Host Model    : {manifest['host'].get('hw_model', 'unknown')} ({manifest['host'].get('machine', '')})",
        f"  WLAN Codename : {manifest['wlan_codename']} (bcm4387c2)",
        f"  Output Dir    : {manifest['output_dir']}",
        f"  Search Roots  : {', '.join(manifest['search_roots'])}",
        "",
        f"Staged Layout ({manifest['staged_count']} file entries):",
    ]
    for entry in manifest["staged_files"]:
        kb = entry["size_bytes"] / 1024.0
        lines.append(
            f"  [{entry['category']:14s}] {entry['staged_relpath']:44s} "
            f"{kb:8.1f} KiB  sha256={entry['sha256'][:16]}..."
        )
    if manifest["missing_optional"]:
        lines.append("")
        lines.append("Optional / Unavailable on this host:")
        for m in manifest["missing_optional"]:
            lines.append(f"  - {m}")
    lines.append("")
    if manifest["dry_run"]:
        lines.append("Dry-run complete: zero files or directories were created.")
    else:
        lines.append(f"Ready to copy '{manifest['output_dir']}' to Windows 11 ARM64 and run:")
        lines.append(r"  powershell.exe -ExecutionPolicy Bypass -File .\Install-M2Firmware.ps1")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description=(
            "Strictly read-only macOS firmware collector for MacBook Air M2 (Mac14,2 / J413). "
            "Stages bcm4387c2 Wi-Fi/BT and AppleISP blobs into brcm/ + AppleFirmware/ + "
            "manifest.json + Install-M2Firmware.ps1."
        )
    )
    ap.add_argument(
        "--out",
        default=str(DEFAULT_OUT_DIR),
        help=f"Output staging directory (refuses /, /System, /Preboot, source/, $HOME, symlinks; default: {DEFAULT_OUT_DIR})",
    )
    ap.add_argument(
        "--dry-run",
        action="store_true",
        help="Scan read-only sources and compute SHA-256 plan without creating or writing any files",
    )
    ap.add_argument(
        "--search-root",
        action="append",
        dest="search_roots",
        default=None,
        help="Override read-only firmware search root (repeatable; defaults to macOS system firmware dirs)",
    )
    ap.add_argument(
        "--codename",
        default=None,
        help=f"Override M2 Wi-Fi board codename (default: auto-detect or '{DEFAULT_M2_CODENAME}')",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON manifest to stdout",
    )
    args = ap.parse_args(argv)

    roots = tuple(Path(r) for r in args.search_roots) if args.search_roots else DEFAULT_SEARCH_ROOTS
    try:
        manifest = collect_and_stage(
            args.out,
            dry_run=args.dry_run,
            search_roots=roots,
            codename=args.codename,
        )
    except UnsafeOutputError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(manifest, indent=2))
    else:
        print(format_report(manifest))
    return 0


if __name__ == "__main__":
    sys.exit(main())

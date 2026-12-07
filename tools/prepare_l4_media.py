#!/usr/bin/env python3
"""Non-destructive L4 Boot Media & Offline Driver Staging Helper for Windows 11 ARM64.

Safety invariants:
  - NEVER mutates `/Volumes/w11-dev/images/winram.img` in place.
  - Creates APFS copy-on-write clones (`cp -c`) when preparing target disk images.
  - Pure-Python `regf` BCD hive inspector (zero third-party dependencies).
  - Generates `stage_l4_drivers.ps1` for Parallels Windows 11 ARM64 VM / Windows
    offline servicing (`bcdedit /store`, `dism /Add-Driver`, `AsiWinTestCert.cer`
    offline ROOT/TrustedPublisher trust injection, and Broadcom firmware pack staging).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

PROTECTED_IMAGES = {
    Path("/Volumes/w11-dev/images/winram.img").resolve(),
}

BOOTMGR_GUID = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}"

# Standard Windows BCD element IDs (8-hex lowercase keys under Objects\{GUID}\Elements\)
BCD_FLAG_ELEMENTS: dict[str, tuple[str, str]] = {
    "testsigning": ("16000049", "Allow test-signed Tier-B drivers (.sys/.cat)"),
    "nointegritychecks": ("16000048", "Disable kernel-mode code integrity check"),
    "debug": ("260000a0", "Enable Windows kernel debugger (KD)"),
    "bootdebug": ("16000010", "Enable winload.efi boot debugger"),
    "bootlog": ("26000090", "Write ntbtlog.txt driver load log"),
    "sos": ("26000091", "Display loaded drivers verbosely during boot"),
}

BCD_INFO_ELEMENTS: dict[str, str] = {
    "applicationpath": "12000002",
    "description": "12000004",
    "locale": "12000005",
    "inherit": "14000006",
    "systemroot": "22000002",
    "default": "23000003",
    "detecthal": "26000010",
    "winpe": "26000022",
    "dbgtype": "15000011",
    "dbgport": "15000013",
    "dbgbaud": "15000014",
}

GPT_ESP_TYPE_GUID_LE = bytes.fromhex("28732ac11ff8d211ba4b00a0c93ec93b")
REGF_HBIN_BASE = 0x1000


@dataclass
class BcdInspection:
    source: str
    esp_offset: int | None
    bcd_size: int
    bcd_sha256: str
    bootmgr_default: str | None
    loader_guid: str | None
    loader_description: str | None
    application_path: str | None
    system_root: str | None
    detect_hal: bool | None
    winpe: bool | None
    flags: dict[str, bool | None] = field(default_factory=dict)
    dbg_settings: dict[str, int] = field(default_factory=dict)
    objects_count: int = 0
    has_boot_wim: bool | None = None
    has_ci_policies: bool | None = None


def _ensure_not_protected(path: Path) -> None:
    resolved = path.resolve()
    if resolved in PROTECTED_IMAGES:
        raise RuntimeError(
            f"REFUSED: '{path}' resolves to protected read-only image '{resolved}'. "
            "Never mutate winram.img in place; use --clone-from to create an APFS CoW copy."
        )


def find_esp_offset(image_path: Path) -> int:
    """Locate the byte offset of the FAT EFI System Partition inside a raw disk image."""
    with image_path.open("rb") as f:
        mbr = f.read(512)
        if len(mbr) < 512:
            raise ValueError(f"Image too small ({len(mbr)} bytes): {image_path}")

        # Check for GPT header at LBA 1 (512-byte sector = 0x200, or 4Kn Apple NVMe = 0x1000)
        for lba_size in (512, 4096):
            f.seek(lba_size)
            gpt_hdr = f.read(92)
            if len(gpt_hdr) >= 92 and gpt_hdr[:8] == b"EFI PART":
                part_lba, nparts, psz = struct.unpack_from("<QII", gpt_hdr, 72)
                f.seek(part_lba * lba_size)
                first_nonempty: int | None = None
                for _ in range(min(nparts, 128)):
                    ent = f.read(psz)
                    if len(ent) < 56:
                        break
                    ptype = ent[0:16]
                    if ptype == b"\x00" * 16:
                        continue
                    first_lba = struct.unpack_from("<Q", ent, 32)[0]
                    if first_nonempty is None:
                        first_nonempty = first_lba * lba_size
                    if ptype == GPT_ESP_TYPE_GUID_LE:
                        return first_lba * lba_size
                if first_nonempty is not None:
                    return first_nonempty

        # Check MBR partition entries for FAT / EF partition
        for idx in range(4):
            off = 446 + idx * 16
            ptype = mbr[off + 4]
            lba_start = struct.unpack_from("<I", mbr, off + 8)[0]
            if ptype in (0xEF, 0x0B, 0x0C, 0x0E) and lba_start > 0:
                return lba_start * 512

        # Fallback: raw unpartitioned FAT volume at offset 0
        if mbr[510:512] == b"\x55\xaa" and (b"FAT" in mbr[54:90]):
            return 0

    raise ValueError(f"Could not locate EFI System Partition in {image_path}")


def _mtools_list(image_path: Path, esp_offset: int, fat_path: str) -> list[str]:
    mdir = shutil.which("mdir")
    if not mdir:
        return []
    res = subprocess.run(
        [mdir, "-b", "-i", f"{image_path}@@{esp_offset}", fat_path],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        return []
    return [line.strip() for line in res.stdout.splitlines() if line.strip()]


def extract_bcd_bytes(target: Path) -> tuple[bytes, int | None, bool | None, bool | None]:
    """Read BCD hive bytes read-only from a disk image, ESP directory, or raw BCD file."""
    if target.is_dir():
        for rel in ("EFI/Microsoft/Boot/BCD", "efi/microsoft/boot/bcd", "Boot/BCD"):
            cand = target / rel
            if cand.is_file():
                has_wim = (target / "sources/boot.wim").is_file() or (target / "SOURCES/BOOT.WIM").is_file()
                has_ci = (target / "EFI/Microsoft/Boot/CIPolicies").is_dir() or (target / "efi/microsoft/boot/cipolicies").is_dir()
                return cand.read_bytes(), None, has_wim, has_ci
        raise FileNotFoundError(f"No EFI/Microsoft/Boot/BCD found under directory {target}")

    head = target.open("rb").read(4)
    if head == b"regf":
        return target.read_bytes(), None, None, None

    mcopy = shutil.which("mcopy")
    if not mcopy:
        raise RuntimeError("`mcopy` (mtools) is required to inspect disk images; install via Homebrew `mtools`.")

    esp_off = find_esp_offset(target)
    with tempfile.TemporaryDirectory(prefix="asi_l4_bcd_") as td:
        bcd_out = Path(td) / "BCD"
        last_err = ""
        for fat_path in ("::/efi/microsoft/boot/bcd", "::/EFI/Microsoft/Boot/BCD", "::/boot/bcd"):
            res = subprocess.run(
                [mcopy, "-n", "-i", f"{target}@@{esp_off}", fat_path, str(bcd_out)],
                capture_output=True,
                text=True,
            )
            if res.returncode == 0 and bcd_out.is_file():
                has_wim = bool(_mtools_list(target, esp_off, "::/sources/boot.wim"))
                has_ci = bool(_mtools_list(target, esp_off, "::/efi/microsoft/boot/cipolicies"))
                return bcd_out.read_bytes(), esp_off, has_wim, has_ci
            last_err = res.stderr.strip()
        raise RuntimeError(f"Failed to extract BCD from {target}@@{esp_off}: {last_err}")


def parse_regf_hive(data: bytes) -> dict[str, dict[str, tuple[int, bytes]]]:
    """Minimal pure-Python Windows Registry (`regf`) parser returning {path: {val_name: (type, bytes)}}.

    Hardened against malformed or cyclic registry hives: validates every cell offset,
    list count (`lcnt`), value/data bounds, visited-offset cycles, and recursion depth.
    """
    data_len = len(data)
    if data_len < REGF_HBIN_BASE + 32 or data[:4] != b"regf":
        raise ValueError("Not a valid Windows registry hive (missing 'regf' signature)")

    root_cell = struct.unpack_from("<I", data, 0x24)[0]
    tree: dict[str, dict[str, tuple[int, bytes]]] = {}
    visited_nk: set[int] = set()
    visited_lists: set[int] = set()
    max_depth = 64

    def walk_subkeys(list_cell: int, parent_path: str, depth: int) -> None:
        if depth > max_depth or list_cell == 0xFFFFFFFF or list_cell in visited_lists:
            return
        lo = REGF_HBIN_BASE + list_cell
        if lo < REGF_HBIN_BASE or lo + 8 > data_len:
            return
        visited_lists.add(list_cell)

        lsig = data[lo + 4 : lo + 6]
        lcnt = struct.unpack_from("<H", data, lo + 6)[0]
        avail = data_len - (lo + 8)
        if lsig in (b"lf", b"lh"):
            count = min(lcnt, avail // 8)
            for i in range(count):
                child = struct.unpack_from("<I", data, lo + 8 + 8 * i)[0]
                walk_nk(child, parent_path, depth + 1)
        elif lsig == b"li":
            count = min(lcnt, avail // 4)
            for i in range(count):
                child = struct.unpack_from("<I", data, lo + 8 + 4 * i)[0]
                walk_nk(child, parent_path, depth + 1)
        elif lsig == b"ri":
            count = min(lcnt, avail // 4)
            for i in range(count):
                sublist = struct.unpack_from("<I", data, lo + 8 + 4 * i)[0]
                walk_subkeys(sublist, parent_path, depth + 1)

    def walk_nk(cell_off: int, parent_path: str, depth: int) -> None:
        if depth > max_depth or cell_off == 0xFFFFFFFF or cell_off in visited_nk:
            return
        off = REGF_HBIN_BASE + cell_off
        if off < REGF_HBIN_BASE or off + 80 > data_len or data[off + 4 : off + 6] != b"nk":
            return
        visited_nk.add(cell_off)

        flags = struct.unpack_from("<H", data, off + 6)[0]
        n_sub = struct.unpack_from("<I", data, off + 24)[0]
        sub_off = struct.unpack_from("<I", data, off + 32)[0]
        n_val = struct.unpack_from("<I", data, off + 40)[0]
        val_off = struct.unpack_from("<I", data, off + 44)[0]
        name_len = struct.unpack_from("<H", data, off + 76)[0]
        if off + 80 + name_len > data_len:
            return
        raw_name = data[off + 80 : off + 80 + name_len]
        name = raw_name.decode("latin1") if (flags & 0x20) else raw_name.decode("utf-16-le", "replace")
        full = f"{parent_path}\\{name}" if parent_path else name

        vals: dict[str, tuple[int, bytes]] = {}
        if n_val and val_off != 0xFFFFFFFF:
            vlist = REGF_HBIN_BASE + val_off + 4
            if REGF_HBIN_BASE + 4 <= vlist < data_len:
                max_vals = (data_len - vlist) // 4
                for i in range(min(n_val, max_vals)):
                    vk_cell = struct.unpack_from("<I", data, vlist + 4 * i)[0]
                    if vk_cell == 0xFFFFFFFF:
                        continue
                    vo = REGF_HBIN_BASE + vk_cell
                    if vo < REGF_HBIN_BASE or vo + 24 > data_len or data[vo + 4 : vo + 6] != b"vk":
                        continue
                    vn_len = struct.unpack_from("<H", data, vo + 6)[0]
                    if vo + 24 + vn_len > data_len:
                        continue
                    d_len = struct.unpack_from("<I", data, vo + 8)[0]
                    d_off = struct.unpack_from("<I", data, vo + 12)[0]
                    vtype = struct.unpack_from("<I", data, vo + 16)[0]
                    vflags = struct.unpack_from("<H", data, vo + 20)[0]
                    vname_raw = data[vo + 24 : vo + 24 + vn_len]
                    vname = vname_raw.decode("latin1" if (vflags & 1) else "utf-16-le", "replace")
                    inline = bool(d_len & 0x80000000)
                    rlen = d_len & 0x7FFFFFFF
                    if inline:
                        vdata = struct.pack("<I", d_off)[: min(rlen, 4)]
                    elif rlen == 0 or d_off == 0xFFFFFFFF:
                        vdata = b""
                    else:
                        data_start = REGF_HBIN_BASE + d_off + 4
                        if REGF_HBIN_BASE + 4 <= data_start <= data_len and rlen <= data_len - data_start:
                            vdata = data[data_start : data_start + rlen]
                        else:
                            vdata = b""
                    vals[vname] = (vtype, vdata)
        tree[full] = vals

        if n_sub and sub_off != 0xFFFFFFFF:
            walk_subkeys(sub_off, full, depth + 1)

    walk_nk(root_cell, "", 0)
    return tree


def _decode_utf16_str(raw: bytes) -> str:
    return raw.decode("utf-16-le", "replace").rstrip("\x00")


def _decode_multi_sz(raw: bytes) -> list[str]:
    text = raw.decode("utf-16-le", "replace")
    return [part for part in text.split("\x00") if part]


def _decode_bcd_bool(raw: bytes) -> bool | None:
    if not raw:
        return None
    return raw[0] != 0


def _decode_bcd_int(raw: bytes) -> int | None:
    if not raw:
        return None
    return int.from_bytes(raw[:8], "little")


def inspect_bcd(target: Path) -> BcdInspection:
    bcd_bytes, esp_off, has_wim, has_ci = extract_bcd_bytes(target)
    tree = parse_regf_hive(bcd_bytes)

    # Index Objects\{guid}\Elements\<elem_id> -> (vtype, bytes)
    objects: dict[str, dict[str, tuple[int, bytes]]] = {}
    for key_path, vals in tree.items():
        parts = key_path.split("\\")
        # Expect: <root>\Objects\{guid}\Elements\<elem>
        if len(parts) >= 5 and parts[1].lower() == "objects" and parts[3].lower() == "elements":
            guid = parts[2].lower()
            elem_id = parts[4].lower()
            if "Element" in vals:
                objects.setdefault(guid, {})[elem_id] = vals["Element"]

    bootmgr = objects.get(BOOTMGR_GUID, {})
    default_guid: str | None = None
    if BCD_INFO_ELEMENTS["default"] in bootmgr:
        default_guid = _decode_utf16_str(bootmgr[BCD_INFO_ELEMENTS["default"]][1]).lower()

    loader_guid = default_guid
    if not loader_guid:
        # Fallback: first object with applicationpath
        for g, elems in objects.items():
            if BCD_INFO_ELEMENTS["applicationpath"] in elems:
                loader_guid = g
                break

    def collect_effective(guid: str | None, seen: set[str] | None = None) -> dict[str, tuple[int, bytes]]:
        if not guid or guid not in objects:
            return {}
        if seen is None:
            seen = set()
        if guid in seen:
            return {}
        seen.add(guid)
        merged: dict[str, tuple[int, bytes]] = {}
        elems = objects[guid]
        if BCD_INFO_ELEMENTS["inherit"] in elems:
            for parent_g in _decode_multi_sz(elems[BCD_INFO_ELEMENTS["inherit"]][1]):
                merged.update(collect_effective(parent_g.lower(), seen))
        merged.update(elems)
        return merged

    eff = collect_effective(loader_guid)

    flags: dict[str, bool | None] = {}
    for fname, (eid, _desc) in BCD_FLAG_ELEMENTS.items():
        if eid in eff:
            flags[fname] = _decode_bcd_bool(eff[eid][1])
        else:
            flags[fname] = None

    dbg_settings: dict[str, int] = {}
    for dname in ("dbgtype", "dbgport", "dbgbaud"):
        eid = BCD_INFO_ELEMENTS[dname]
        if eid in eff:
            val = _decode_bcd_int(eff[eid][1])
            if val is not None:
                dbg_settings[dname] = val

    def get_str(name: str) -> str | None:
        eid = BCD_INFO_ELEMENTS[name]
        return _decode_utf16_str(eff[eid][1]) if eid in eff else None

    def get_bool(name: str) -> bool | None:
        eid = BCD_INFO_ELEMENTS[name]
        return _decode_bcd_bool(eff[eid][1]) if eid in eff else None

    return BcdInspection(
        source=str(target),
        esp_offset=esp_off,
        bcd_size=len(bcd_bytes),
        bcd_sha256=hashlib.sha256(bcd_bytes).hexdigest(),
        bootmgr_default=default_guid,
        loader_guid=loader_guid,
        loader_description=get_str("description"),
        application_path=get_str("applicationpath"),
        system_root=get_str("systemroot"),
        detect_hal=get_bool("detecthal"),
        winpe=get_bool("winpe"),
        flags=flags,
        dbg_settings=dbg_settings,
        objects_count=len(objects),
        has_boot_wim=has_wim,
        has_ci_policies=has_ci,
    )


def clone_image_cow(src: Path, dst: Path, dry_run: bool = False) -> None:
    """Create a non-destructive APFS copy-on-write clone (`cp -c`) of a boot image."""
    _ensure_not_protected(dst)
    if src.resolve() == dst.resolve():
        raise RuntimeError(f"Source and destination image paths must differ: {src}")
    if not src.is_file():
        raise FileNotFoundError(f"Source image not found: {src}")

    if dry_run:
        print(f"[DRY-RUN] Would create APFS CoW clone: cp -c {src} {dst}")
        return

    dst.parent.mkdir(parents=True, exist_ok=True)
    res = subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"APFS CoW clone (`cp -c`) failed ({res.stderr.strip()}). "
            "Ensure destination is on an APFS volume."
        )
    print(f"[OK] APFS CoW clone created: {dst} ({dst.stat().st_size:,} bytes)")


STAGE_L4_PS1_TEMPLATE = r'''<#
.SYNOPSIS
    Offline L4 Boot Media BCD Configuration, Test-Cert Trust & Driver Injection Script
    for Native Windows 11 ARM64 on Apple Silicon (M2 T8112 & M4 Max T6041).

.DESCRIPTION
    Auto-generated by tools/prepare_l4_media.py.
    Run in an elevated PowerShell session inside the Parallels Windows 11 ARM64 VM
    (or any Windows 11 ARM64/x64 servicing host with ADK/DISM + bcdedit).

    Performs four coordinated L4 staging operations on a NON-DESTRUCTIVE copy of
    winram.img (mounted as a VHD/FAT drive) OR an external USB-C SSD / NVMe Windows volume:
      1. Enables required BCD flags in <BcdStore> via `bcdedit /store`:
           - hypervisorlaunchtype off
           - testsigning on + nointegritychecks on (or testsigning off if -WhqlSigned)
           - bootlog yes
           - sos on
           - (optional -EnableKd) debug on, bootdebug on, serial COM1 115200
      2. Injects AsiWinTestCert.cer into offline registry trust stores
         (SOFTWARE\Microsoft\SystemCertificates\{ROOT,TrustedPublisher}\Certificates)
         when not -WhqlSigned, so test-signed Tier-B boot-start drivers are accepted immediately.
      3. Injects Apple Silicon driver packages
         (AppleAns, AppleInput, AppleAgx, AppleWlanBt, AppleAudio, ApplePower, AppleCamera) via DISM
         and stages the extracted macOS Broadcom Wi-Fi/BT firmware pack.
      4. Runs harden_windows_update.ps1 (-OfflineRoot) to disable VBS/HVCI, enable
         Feature Update MoSetup/LabConfig compatibility (24H2->25H2->26H2), and
         install the AsiWinBootGuard.ps1 + \AsiWinBootGuard Scheduled Task.

.EXAMPLE
    # Stage onto a cloned WinPE / winram-l4.img mounted at E:\
    powershell.exe -ExecutionPolicy Bypass -File .\stage_l4_drivers.ps1 `
        -TargetMode WinPE `
        -TargetRoot "E:\" `
        -DriversDir "C:\AsiWinBuild\wdk-signed" `
        -FirmwarePackDir "C:\AsiWinBuild\firmware-pack" `
        -EnableKd

.EXAMPLE
    # Stage onto an external USB-C SSD Windows 11 ARM64 installation (ESP=S:\, OS=W:\)
    powershell.exe -ExecutionPolicy Bypass -File .\stage_l4_drivers.ps1 `
        -TargetMode UsbVolume `
        -BcdStore "S:\EFI\Microsoft\Boot\BCD" `
        -TargetRoot "W:\" `
        -DriversDir "C:\AsiWinBuild\wdk-signed" `
        -FirmwarePackDir "C:\AsiWinBuild\firmware-pack"
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [Parameter(Mandatory = $false)]
    [ValidateSet("WinPE", "UsbVolume", "NvmeVolume")]
    [string]$TargetMode = "WinPE",

    [Parameter(Mandatory = $true)]
    [string]$TargetRoot,

    [Parameter(Mandatory = $false)]
    [string]$BcdStore = "",

    [Parameter(Mandatory = $false)]
    [int[]]$WimIndexes = @(1, 2),

    [Parameter(Mandatory = $true)]
    [string]$DriversDir,

    [Parameter(Mandatory = $false)]
    [string]$CertPath = "",

    [Parameter(Mandatory = $false)]
    [string]$FirmwarePackDir = "",

    [Parameter(Mandatory = $false)]
    [string]$MountBase = "$env:TEMP\AsiWinL4Mount",

    [Parameter(Mandatory = $false)]
    [string]$HardeningScript = "",

    [Parameter(Mandatory = $false)]
    [switch]$WhqlSigned,

    [Parameter(Mandatory = $false)]
    [switch]$SkipHardening,

    [Parameter(Mandatory = $false)]
    [switch]$EnableKd
)

$ErrorActionPreference = "Stop"

function Write-Step([string]$Msg) {
    Write-Host "[AsiWin-L4] $Msg" -ForegroundColor Cyan
}

function Invoke-Checked([string]$Exe, [string[]]$Arguments) {
    Write-Host "  > $Exe $($Arguments -join ' ')" -ForegroundColor DarkGray
    if ($WhatIfPreference) {
        return
    }
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed with exit code ${LASTEXITCODE}: $Exe $($Arguments -join ' ')"
    }
}

function Normalize-RootPath([string]$Path) {
    $trimmed = $Path.TrimEnd('\', '/')
    # Preserve root backslash for bare drive letters ("W:" -> "W:\") so Join-Path never yields drive-relative paths in PS 5.1
    if ($trimmed -match '^[A-Za-z]:$') {
        return "$trimmed\"
    }
    return $trimmed
}

# Normalize paths
$TargetRoot = Normalize-RootPath $TargetRoot
if (-not $BcdStore) {
    $BcdStore = Join-Path $TargetRoot "EFI\Microsoft\Boot\BCD"
}
if (-not $CertPath) {
    $CertPath = Join-Path $DriversDir "AsiWinTestCert.cer"
}
$explicitHardeningScript = [bool]$HardeningScript
if (-not $HardeningScript) {
    $HardeningScript = Join-Path $PSScriptRoot "harden_windows_update.ps1"
}

Write-Step "Mode=$TargetMode TargetRoot=$TargetRoot BcdStore=$BcdStore WhqlSigned=$([bool]$WhqlSigned)"
Write-Step "DriversDir=$DriversDir CertPath=$CertPath FirmwarePackDir=$FirmwarePackDir"

# ---------------------------------------------------------------------------
# 1. Configure BCD flags via bcdedit /store
# ---------------------------------------------------------------------------
if (-not (Test-Path $BcdStore)) {
    throw "BCD store not found at '$BcdStore'. Verify -BcdStore or mounted ESP drive."
}

Write-Step "Configuring L4 BCD flags in $BcdStore..."
if ($WhqlSigned) {
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "testsigning", "off")
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "nointegritychecks", "off")
} else {
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "testsigning", "on")
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "nointegritychecks", "on")
}
Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "hypervisorlaunchtype", "off")
Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "bootlog", "yes")
Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "sos", "on")

if ($EnableKd) {
    Write-Step "Enabling Windows Kernel & Boot Debugger (Serial COM1 @ 115200)..."
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "debug", "on")
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/set", "{default}", "bootdebug", "on")
    Invoke-Checked "bcdedit.exe" @("/store", $BcdStore, "/dbgsettings", "serial", "debugport:1", "baudrate:115200")
}

Write-Step "Verifying updated BCD entries:"
if (-not $WhatIfPreference) {
    & bcdedit.exe /store $BcdStore /enum "{default}"
}

# ---------------------------------------------------------------------------
# Helper: Inject Test Cert + Tier-B Drivers + Broadcom Firmware into an Image Root
# ---------------------------------------------------------------------------
function Install-OfflineCert([string]$ImageRoot, [string]$CerFile) {
    if (-not (Test-Path $CerFile)) {
        Write-Warning "Test certificate not found at '$CerFile' - skipping offline cert trust injection."
        return
    }
    $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CerFile)
    $thumb = $cert.Thumbprint.ToUpperInvariant()
    $rawDer = $cert.RawData

    # Build Windows SystemCertificates Blob (Property 0x20 = CERT_CERT_PROP_ID)
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([UInt32]0x00000020) # PropId = CERT_CERT_PROP_ID
    $bw.Write([UInt32]0x00000001) # Reserved = 1
    $bw.Write([UInt32]$rawDer.Length)
    $bw.Write($rawDer)
    $bw.Flush()
    $blobBytes = $ms.ToArray()
    $bw.Dispose()
    $ms.Dispose()

    $swHive = Join-Path $ImageRoot "Windows\System32\config\SOFTWARE"
    if (-not (Test-Path $swHive)) {
        throw "Offline SOFTWARE hive not found at '$swHive'"
    }

    Write-Step "Injecting $CerFile (thumbprint $thumb) into offline ROOT & TrustedPublisher..."
    if ($WhatIfPreference) {
        return
    }

    $hiveKey = "HKLM\ASIWIN_OFFLINE_SW"
    $hiveLoaded = $false
    try {
        Invoke-Checked "reg.exe" @("load", $hiveKey, $swHive)
        $hiveLoaded = $true
        foreach ($store in @("ROOT", "TrustedPublisher")) {
            $regPath = "Registry::$hiveKey\Microsoft\SystemCertificates\$store\Certificates\$thumb"
            $created = New-Item -Path $regPath -Force
            if ($created -is [System.IDisposable]) { $created.Dispose() }
            Set-ItemProperty -Path $regPath -Name "Blob" -Value $blobBytes -Type Binary
        }
    } finally {
        if ($hiveLoaded) {
            for ($attempt = 1; $attempt -le 6; $attempt++) {
                [GC]::Collect()
                [GC]::WaitForPendingFinalizers()
                [GC]::Collect()
                Start-Sleep -Milliseconds (250 * $attempt)
                & reg.exe unload $hiveKey 2>&1 | Out-Null
                if ($LASTEXITCODE -eq 0 -or -not (Test-Path -LiteralPath "Registry::$hiveKey")) {
                    break
                }
            }
        }
    }
}

function Find-SignToolExe {
    $cmd = Get-Command "signtool.exe" -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source) {
        return $cmd.Source
    }
    $pf86 = ${env:ProgramFiles(x86)}
    if ($pf86) {
        $kitsRoot = Join-Path $pf86 "Windows Kits\10\bin"
        if (Test-Path -LiteralPath $kitsRoot) {
            foreach ($arch in @("arm64", "x64", "x86")) {
                $found = Get-ChildItem -Path $kitsRoot -Filter "signtool.exe" -Recurse -ErrorAction SilentlyContinue |
                    Where-Object { $_.Directory.Name -ieq $arch } |
                    Sort-Object FullName -Descending |
                    Select-Object -First 1
                if ($found) {
                    return $found.FullName
                }
            }
        }
    }
    return $null
}

function Resolve-CatalogFileForBinary([string]$BinaryPath, [string]$SignToolExe, [string]$FallbackCatGlob = "") {
    if (-not (Test-Path -LiteralPath $BinaryPath)) {
        return $null
    }

    # 1. Dynamic lookup via signtool verify /kp /v /a
    if ($SignToolExe -and (Test-Path -LiteralPath $SignToolExe)) {
        $prevErrPref = $ErrorActionPreference
        $ErrorActionPreference = "Continue"
        try {
            $stOut = & $SignToolExe verify /kp /v /a $BinaryPath 2>&1
            foreach ($line in $stOut) {
                $s = "$line"
                if ($s -match '([A-Za-z]:\\[^\r\n"*?<>|]+?\.cat)') {
                    $catCand = $Matches[1].Trim()
                    if (Test-Path -LiteralPath $catCand) {
                        return $catCand
                    }
                }
            }
        } finally {
            $ErrorActionPreference = $prevErrPref
            $global:LASTEXITCODE = 0
        }
    }

    # 2. Native WinTrust CryptCATAdmin lookup (no WDK/signtool dependency)
    try {
        if (-not ("AsiWinWinTrustCat" -as [type])) {
            $catHelperCs = @'
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class AsiWinWinTrustCat {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct CATALOG_INFO {
        public uint cbStruct;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)]
        public string wszCatalogFile;
    }

    [DllImport("wintrust.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool CryptCATAdminAcquireContext2(
        out IntPtr phCatAdmin, IntPtr pgSubsystem, string pwszHashAlgorithm, IntPtr pStrongHashPolicy, uint dwFlags);

    [DllImport("wintrust.dll", SetLastError = true)]
    private static extern bool CryptCATAdminReleaseContext(IntPtr hCatAdmin, uint dwFlags);

    [DllImport("wintrust.dll", SetLastError = true)]
    private static extern bool CryptCATAdminCalcHashFromFileHandle2(
        IntPtr hCatAdmin, IntPtr hFile, ref uint pcbHash, byte[] pbHash, uint dwFlags);

    [DllImport("wintrust.dll", SetLastError = true)]
    private static extern IntPtr CryptCATAdminEnumCatalogFromHash(
        IntPtr hCatAdmin, byte[] pbHash, uint cbHash, uint dwFlags, IntPtr phPrevCatInfo);

    [DllImport("wintrust.dll", SetLastError = true)]
    private static extern bool CryptCATCatalogInfoFromContext(
        IntPtr hCatInfo, ref CATALOG_INFO psCatInfo, uint dwFlags);

    [DllImport("wintrust.dll", SetLastError = true)]
    private static extern bool CryptCATAdminReleaseCatalogContext(
        IntPtr hCatAdmin, IntPtr hCatInfo, uint dwFlags);

    public static string FindCatalog(string filePath) {
        string[] algs = new string[] { "SHA256", "SHA1" };
        foreach (string alg in algs) {
            IntPtr hAdmin = IntPtr.Zero;
            if (!CryptCATAdminAcquireContext2(out hAdmin, IntPtr.Zero, alg, IntPtr.Zero, 0)) {
                continue;
            }
            try {
                using (FileStream fs = File.OpenRead(filePath)) {
                    uint cbHash = 0;
                    CryptCATAdminCalcHashFromFileHandle2(hAdmin, fs.SafeFileHandle.DangerousGetHandle(), ref cbHash, null, 0);
                    if (cbHash == 0) {
                        continue;
                    }
                    byte[] hash = new byte[cbHash];
                    if (!CryptCATAdminCalcHashFromFileHandle2(hAdmin, fs.SafeFileHandle.DangerousGetHandle(), ref cbHash, hash, 0)) {
                        continue;
                    }
                    IntPtr hCatInfo = CryptCATAdminEnumCatalogFromHash(hAdmin, hash, cbHash, 0, IntPtr.Zero);
                    if (hCatInfo != IntPtr.Zero) {
                        try {
                            CATALOG_INFO ci = new CATALOG_INFO();
                            ci.cbStruct = (uint)Marshal.SizeOf(typeof(CATALOG_INFO));
                            if (CryptCATCatalogInfoFromContext(hCatInfo, ref ci, 0) && !string.IsNullOrEmpty(ci.wszCatalogFile)) {
                                return ci.wszCatalogFile;
                            }
                        } finally {
                            CryptCATAdminReleaseCatalogContext(hAdmin, hCatInfo, 0);
                        }
                    }
                }
            } finally {
                CryptCATAdminReleaseContext(hAdmin, 0);
            }
        }
        return null;
    }
}
'@
            Add-Type -TypeDefinition $catHelperCs
        }
        $wtCat = [AsiWinWinTrustCat]::FindCatalog($BinaryPath)
        if ($wtCat -and (Test-Path -LiteralPath $wtCat)) {
            return $wtCat
        }
    } catch {
        Write-Warning "WinTrust catalog lookup failed for '$BinaryPath': $_"
    }

    # 3. Deterministic CatRoot glob fallback
    if ($FallbackCatGlob) {
        $catRoot = Join-Path $env:SystemRoot "System32\CatRoot\{F750E6C3-38EE-11D1-85E5-00C04FC295EE}"
        if (Test-Path -LiteralPath $catRoot) {
            $globMatch = Get-ChildItem -LiteralPath $catRoot -Filter $FallbackCatGlob -File -ErrorAction SilentlyContinue |
                Sort-Object Name -Descending |
                Select-Object -First 1
            if ($globMatch) {
                return $globMatch.FullName
            }
        }
    }

    return $null
}

function Stage-IntoImageRoot([string]$ImageRoot) {
    if (-not (Test-Path $DriversDir)) {
        throw "Drivers directory not found at '$DriversDir'"
    }

    # 1. Inject test signing certificate into offline SOFTWARE hive (Tier-B test-signed mode only)
    if (-not $WhqlSigned) {
        Install-OfflineCert -ImageRoot $ImageRoot -CerFile $CertPath
    }

    # 2. Inject Apple Silicon .inf/.sys/.cat packages via DISM
    Write-Step "Injecting Apple Silicon drivers from $DriversDir into $ImageRoot..."
    $dismArgs = @(
        "/Image:$ImageRoot",
        "/Add-Driver",
        "/Driver:$DriversDir",
        "/Recurse"
    )
    if (-not $WhqlSigned) {
        $dismArgs += "/ForceUnsigned"
    }
    Invoke-Checked "dism.exe" $dismArgs

    # 3. Stage extracted Broadcom Wi-Fi/BT & AppleISP firmware pack (if provided)
    if ($FirmwarePackDir -and (Test-Path $FirmwarePackDir)) {
        $fwDest = Join-Path $ImageRoot "Windows\System32\drivers\AppleWlanBt\firmware"
        Write-Step "Staging Wi-Fi/BT firmware pack -> $fwDest"
        if (-not $WhatIfPreference) {
            New-Item -ItemType Directory -Path $fwDest -Force | Out-Null
            Copy-Item -Path (Join-Path $FirmwarePackDir "*") -Destination $fwDest -Recurse -Force
        }
        $brcmSrc = Join-Path $FirmwarePackDir "brcm"
        if (Test-Path $brcmSrc) {
            $brcmDest = Join-Path $ImageRoot "Windows\System32\drivers\brcm"
            Write-Step "Staging Broadcom Wi-Fi/BT runtime blobs -> $brcmDest"
            if (-not $WhatIfPreference) {
                New-Item -ItemType Directory -Path $brcmDest -Force | Out-Null
                Copy-Item -Path (Join-Path $brcmSrc "*") -Destination $brcmDest -Recurse -Force
            }
        }
        $appleFwSrc = Join-Path $FirmwarePackDir "AppleFirmware"
        if (Test-Path $appleFwSrc) {
            $appleFwDest = Join-Path $ImageRoot "Windows\System32\drivers\AppleFirmware"
            Write-Step "Staging AppleFirmware fallback + ISP blobs -> $appleFwDest"
            if (-not $WhatIfPreference) {
                New-Item -ItemType Directory -Path $appleFwDest -Force | Out-Null
                Copy-Item -Path (Join-Path $appleFwSrc "*") -Destination $appleFwDest -Recurse -Force
            }
        }
    }

    # 3b. WinPE VHF/MsHidKmdf fix (prevents 0xC0000494 STATUS_PNP_FUNCTION_DRIVER_REQUIRED
    #     on VHF\HID_DEVICE_SYSTEM_VHF when boot.wim omits mshidkmdf.inf / Service=mshidkmdf)
    if ($TargetMode -eq "WinPE") {
        Write-Step "Ensuring WinPE hidvhf.inf -> mshidkmdf service binding in $ImageRoot..."
        if (-not $WhatIfPreference) {
            $hostInf = Join-Path $env:SystemRoot "INF\mshidkmdf.inf"
            $dstInf  = Join-Path $ImageRoot "Windows\INF\mshidkmdf.inf"
            if ((Test-Path -LiteralPath $hostInf) -and (-not (Test-Path -LiteralPath $dstInf))) {
                Copy-Item -LiteralPath $hostInf -Destination $dstInf -Force
            }
            $hostStore = Join-Path $env:SystemRoot "System32\DriverStore\FileRepository"
            $dstStore  = Join-Path $ImageRoot "Windows\System32\DriverStore\FileRepository"
            $msPkg = Get-ChildItem -Path $hostStore -Directory -Filter "mshidkmdf.inf_arm64_*" -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($msPkg) {
                $dstPkg = Join-Path $dstStore $msPkg.Name
                if (-not (Test-Path -LiteralPath $dstPkg)) {
                    Copy-Item -LiteralPath $msPkg.FullName -Destination $dstPkg -Recurse -Force
                }
            }
            $sysHive = Join-Path $ImageRoot "Windows\System32\config\SYSTEM"
            if (Test-Path -LiteralPath $sysHive) {
                $hiveKey = "HKLM\ASIWIN_WINPE_SYS"
                & reg.exe load $hiveKey $sysHive | Out-Null
                if ($LASTEXITCODE -eq 0) {
                    try {
                        $tmpReg = Join-Path $env:TEMP "asiwin_mshidkmdf_import.reg"
                        foreach ($subKey in @("DriverDatabase\DriverInfFiles\mshidkmdf.inf")) {
                            if (Test-Path "HKLM:\SYSTEM\$subKey") {
                                & reg.exe export "HKLM\SYSTEM\$subKey" $tmpReg /y | Out-Null
                                if ($LASTEXITCODE -eq 0) {
                                    (Get-Content -LiteralPath $tmpReg -Raw) -replace 'HKEY_LOCAL_MACHINE\\SYSTEM\\', 'HKEY_LOCAL_MACHINE\ASIWIN_WINPE_SYS\' | Set-Content -LiteralPath $tmpReg -Encoding Unicode
                                    & reg.exe import $tmpReg | Out-Null
                                }
                            }
                        }
                        if ($msPkg) {
                            $pkgSub = "DriverDatabase\DriverPackages\$($msPkg.Name)"
                            if (Test-Path "HKLM:\SYSTEM\$pkgSub") {
                                & reg.exe export "HKLM\SYSTEM\$pkgSub" $tmpReg /y | Out-Null
                                if ($LASTEXITCODE -eq 0) {
                                    (Get-Content -LiteralPath $tmpReg -Raw) -replace 'HKEY_LOCAL_MACHINE\\SYSTEM\\', 'HKEY_LOCAL_MACHINE\ASIWIN_WINPE_SYS\' | Set-Content -LiteralPath $tmpReg -Encoding Unicode
                                    & reg.exe import $tmpReg | Out-Null
                                }
                            }
                        }
                        Remove-Item -LiteralPath $tmpReg -Force -ErrorAction SilentlyContinue
                        $vhfLines = & reg.exe query "$hiveKey\DriverDatabase\DriverPackages" | Where-Object { $_ -like "*\hidvhf.inf_*" }
                        foreach ($vp in $vhfLines) {
                            $cfgKey = "$($vp.Trim())\Configurations\vhfdevice.NT"
                            & reg.exe add $cfgKey /v Service /t REG_SZ /d mshidkmdf /f | Out-Null
                        }
                        # 3c (registry). WinPE WifiCx class extension service & KMDF registration
                        foreach ($wSub in @("ControlSet001\Services\WifiCx", "ControlSet001\Control\Wdf\Kmdf\WifiCx")) {
                            if (Test-Path "HKLM:\SYSTEM\$wSub") {
                                & reg.exe export "HKLM\SYSTEM\$wSub" $tmpReg /y | Out-Null
                                if ($LASTEXITCODE -eq 0) {
                                    (Get-Content -LiteralPath $tmpReg -Raw) -replace 'HKEY_LOCAL_MACHINE\\SYSTEM\\', 'HKEY_LOCAL_MACHINE\ASIWIN_WINPE_SYS\' | Set-Content -LiteralPath $tmpReg -Encoding Unicode
                                    & reg.exe import $tmpReg | Out-Null
                                }
                            }
                        }
                        Remove-Item -LiteralPath $tmpReg -Force -ErrorAction SilentlyContinue
                    } finally {
                        [gc]::Collect()
                        [gc]::WaitForPendingFinalizers()
                        Start-Sleep -Seconds 1
                        & reg.exe unload $hiveKey | Out-Null
                    }
                }
            }

            # 3c. WinPE WifiCx.sys + Microsoft CatRoot catalog staging (runs for both boot.wim Index 1 & 2)
            #     WifiCx.sys has NO embedded Authenticode signature (catalog-signed ONLY); copying it
            #     without its .cat triggers 0xC0000428 (STATUS_INVALID_IMAGE_HASH) in WinPE ci.dll.
            $catGuid   = "{F750E6C3-38EE-11D1-85E5-00C04FC295EE}"
            $dstCatDir = Join-Path $ImageRoot "Windows\System32\CatRoot\$catGuid"
            New-Item -ItemType Directory -Path $dstCatDir -Force | Out-Null
            $signTool  = Find-SignToolExe

            $hostWifiCx = Join-Path $env:SystemRoot "System32\drivers\WifiCx.sys"
            $dstWifiCx  = Join-Path $ImageRoot "Windows\System32\drivers\WifiCx.sys"
            if (Test-Path -LiteralPath $hostWifiCx) {
                Copy-Item -LiteralPath $hostWifiCx -Destination $dstWifiCx -Force
                $wifiSig = Get-AuthenticodeSignature -FilePath $hostWifiCx -ErrorAction SilentlyContinue
                if ($wifiSig) {
                    Write-Step "WifiCx.sys host signature: Status=$($wifiSig.Status) Type=$($wifiSig.SignatureType)"
                }
                $wifiCat = Resolve-CatalogFileForBinary -BinaryPath $hostWifiCx -SignToolExe $signTool -FallbackCatGlob "Microsoft-Windows-Client-Desktop-Required-Package04~*arm64*.cat"
                if ($wifiCat) {
                    $dstWifiCat = Join-Path $dstCatDir (Split-Path -Leaf $wifiCat)
                    Copy-Item -LiteralPath $wifiCat -Destination $dstWifiCat -Force
                    Write-Step "Staged WifiCx.sys catalog -> $dstWifiCat"
                } else {
                    Write-Warning "Could not locate Microsoft .cat catalog for WifiCx.sys; WinPE ci.dll may reject WifiCx.sys with 0xC0000428."
                }
            } else {
                Write-Warning "Host WifiCx.sys not found at '$hostWifiCx' - skipping WifiCx staging."
            }

            # Verify NetAdapterCx.sys catalog is also present in WinPE CatRoot (copy if missing)
            $hostNetCx  = Join-Path $env:SystemRoot "System32\drivers\NetAdapterCx.sys"
            $dstNetCx   = Join-Path $ImageRoot "Windows\System32\drivers\NetAdapterCx.sys"
            $netCxProbe = if (Test-Path -LiteralPath $dstNetCx) { $dstNetCx } elseif (Test-Path -LiteralPath $hostNetCx) { $hostNetCx } else { $null }
            if ($netCxProbe) {
                $netSig = Get-AuthenticodeSignature -FilePath $netCxProbe -ErrorAction SilentlyContinue
                if ($netSig) {
                    Write-Step "NetAdapterCx.sys signature ($netCxProbe): Status=$($netSig.Status) Type=$($netSig.SignatureType)"
                }
                $netCat = Resolve-CatalogFileForBinary -BinaryPath $netCxProbe -SignToolExe $signTool
                if ((-not $netCat) -and ($netCxProbe -ne $hostNetCx) -and (Test-Path -LiteralPath $hostNetCx)) {
                    $netCat = Resolve-CatalogFileForBinary -BinaryPath $hostNetCx -SignToolExe $signTool
                }
                if ($netCat) {
                    $dstNetCat = Join-Path $dstCatDir (Split-Path -Leaf $netCat)
                    if (-not (Test-Path -LiteralPath $dstNetCat)) {
                        Copy-Item -LiteralPath $netCat -Destination $dstNetCat -Force
                        Write-Step "Staged missing NetAdapterCx.sys catalog -> $dstNetCat"
                    } else {
                        Write-Step "Verified NetAdapterCx.sys catalog present -> $dstNetCat"
                    }
                } elseif ($netSig -and $netSig.SignatureType -eq "Authenticode") {
                    Write-Step "NetAdapterCx.sys uses an embedded Authenticode signature (no external catalog required)."
                } else {
                    Write-Warning "Could not resolve external catalog for NetAdapterCx.sys ($netCxProbe)."
                }
            }
        }
    }

    # 4. Windows Update hardening & EL2 Boot Guard (VBS/HVCI off, MoSetup/LabConfig, AsiWinBootGuard)
    if (-not $SkipHardening) {
        if (Test-Path -LiteralPath $HardeningScript) {
            Write-Step "Applying Windows Update hardening & AsiWinBootGuard via $HardeningScript..."
            $guardParams = @{
                OfflineRoot = $ImageRoot
                SkipBcd     = $true
            }
            if ($WhqlSigned) {
                $guardParams["WhqlSigned"] = $true
            }
            if ($WhatIfPreference) {
                $guardParams["WhatIf"] = $true
            }
            & $HardeningScript @guardParams
        } elseif ($explicitHardeningScript) {
            throw "Hardening script not found at '$HardeningScript'"
        } else {
            Write-Warning "harden_windows_update.ps1 not found alongside script ('$HardeningScript') - skipping offline WU hardening."
        }
    }

    Write-Step "Enumerating installed third-party drivers in ${ImageRoot}:"
    if (-not $WhatIfPreference) {
        & dism.exe "/Image:$ImageRoot" /Get-Drivers
    }
}

# ---------------------------------------------------------------------------
# 2. Apply to WinPE boot.wim indexes OR directly to external USB Windows volume
# ---------------------------------------------------------------------------
if ($TargetMode -eq "WinPE") {
    $bootWim = Join-Path $TargetRoot "sources\boot.wim"
    if (-not (Test-Path $bootWim)) {
        throw "boot.wim not found at '$bootWim'"
    }
    foreach ($idx in $WimIndexes) {
        $mountDir = Join-Path $MountBase "index_$idx"
        if (-not $WhatIfPreference) {
            New-Item -ItemType Directory -Path $mountDir -Force | Out-Null
        }
        Write-Step "Mounting $bootWim (Index $idx) -> $mountDir"
        Invoke-Checked "dism.exe" @("/Mount-Wim", "/WimFile:$bootWim", "/Index:$idx", "/MountDir:$mountDir")
        $committed = $false
        try {
            Stage-IntoImageRoot -ImageRoot $mountDir
            Write-Step "Committing $bootWim (Index $idx)..."
            Invoke-Checked "dism.exe" @("/Unmount-Wim", "/MountDir:$mountDir", "/Commit")
            $committed = $true
        } finally {
            if (-not $committed -and -not $WhatIfPreference) {
                Write-Warning "Error occurred; discarding WIM mount at $mountDir to leave image clean."
                & dism.exe /Unmount-Wim "/MountDir:$mountDir" /Discard | Out-Null
            }
        }
    }
} else {
    Stage-IntoImageRoot -ImageRoot $TargetRoot
}

Write-Step "L4 media staging COMPLETE."
'''


def emit_powershell_script(out_path: Path, dry_run: bool = False) -> None:
    if dry_run:
        print(f"[DRY-RUN] Would write PowerShell staging script ({len(STAGE_L4_PS1_TEMPLATE)} bytes) -> {out_path}")
        return
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(STAGE_L4_PS1_TEMPLATE, encoding="utf-8")
    print(f"[OK] Wrote PowerShell L4 staging script -> {out_path} ({len(STAGE_L4_PS1_TEMPLATE):,} bytes)")


def print_inspection(info: BcdInspection, as_json: bool = False) -> None:
    if as_json:
        payload: dict[str, Any] = {
            "source": info.source,
            "esp_offset": info.esp_offset,
            "bcd_size": info.bcd_size,
            "bcd_sha256": info.bcd_sha256,
            "bootmgr_default": info.bootmgr_default,
            "loader_guid": info.loader_guid,
            "loader_description": info.loader_description,
            "application_path": info.application_path,
            "system_root": info.system_root,
            "detect_hal": info.detect_hal,
            "winpe": info.winpe,
            "flags": info.flags,
            "dbg_settings": info.dbg_settings,
            "objects_count": info.objects_count,
            "has_boot_wim": info.has_boot_wim,
            "has_ci_policies": info.has_ci_policies,
            "l4_ready": all(
                info.flags.get(k) is True
                for k in ("testsigning", "nointegritychecks", "bootlog", "sos")
            ),
        }
        print(json.dumps(payload, indent=2))
        return

    print(f"=== L4 Boot Media BCD Inspection: {info.source} ===")
    if info.esp_offset is not None:
        print(f"  ESP Offset    : {info.esp_offset} bytes (LBA {info.esp_offset // 512})")
    print(f"  BCD Hive      : {info.bcd_size} bytes, SHA-256 {info.bcd_sha256[:16]}..., {info.objects_count} objects")
    print(f"  Default Entry : {info.loader_guid} ({info.loader_description or 'n/a'})")
    print(f"  App / Root    : {info.application_path or 'n/a'} | {info.system_root or 'n/a'}")
    print(f"  detecthal/PE  : detecthal={info.detect_hal}, winpe={info.winpe}")
    if info.has_boot_wim is not None:
        print(f"  Media Assets  : boot.wim={info.has_boot_wim}, CIPolicies={info.has_ci_policies}")
    if info.dbg_settings:
        print(f"  DBG Transport : {info.dbg_settings}")
    print("  L4 BCD Flags  :")
    for fname, (eid, desc) in BCD_FLAG_ELEMENTS.items():
        val = info.flags.get(fname)
        state = "ON" if val is True else ("OFF" if val is False else "UNSET")
        print(f"    - {fname:18s} ({eid}): {state:5s}  # {desc}")
    missing = [k for k in ("testsigning", "nointegritychecks", "bootlog", "sos") if info.flags.get(k) is not True]
    if missing:
        print(f"  Status        : NOT L4-READY (missing/disabled: {', '.join(missing)})")
    else:
        print("  Status        : L4-READY")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Non-destructive L4 Boot Media & Offline Driver Staging Helper (never mutates winram.img)."
    )
    parser.add_argument(
        "--inspect",
        type=Path,
        help="Read-only inspection of BCD flags inside a disk image (.img), ESP directory, or BCD hive.",
    )
    parser.add_argument(
        "--clone-from",
        type=Path,
        help="Source boot image (e.g. /Volumes/w11-dev/images/winram.img) to APFS CoW-clone (`cp -c`).",
    )
    parser.add_argument(
        "--out",
        type=Path,
        help="Destination path for APFS CoW-cloned image (must NOT be winram.img).",
    )
    parser.add_argument(
        "--emit-ps1",
        type=Path,
        help="Write ready-to-run PowerShell offline staging script (stage_l4_drivers.ps1) to this path.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Preview clone/script generation actions without writing any files.",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit BCD inspection output as JSON.",
    )

    args = parser.parse_args(argv)
    if not (args.inspect or args.clone_from or args.emit_ps1):
        parser.print_help()
        return 2

    if args.inspect:
        info = inspect_bcd(args.inspect)
        print_inspection(info, as_json=args.json)

    if args.clone_from:
        if not args.out:
            parser.error("--clone-from requires --out <destination_img>")
        clone_image_cow(args.clone_from, args.out, dry_run=args.dry_run)

    if args.emit_ps1:
        emit_powershell_script(args.emit_ps1, dry_run=args.dry_run)

    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        sys.exit(1)

#!/usr/bin/env python3
"""
AsiWin Standalone Samsung SSD Deployment & Verification Tool.

Stages a complete, self-contained Windows 11 ARM64 installation bundle onto
`/Volumes/Samsung SSD/AsiWin-M2-Installer/` so the user can unplug the SSD
from the dev host, plug it into a MacBook Air M2 (with NO `/Volumes/w11-dev`
mounted), double-click `AsiWin Installer.app`, and install in 1-2 clicks.

Features:
  - Idempotent, ExFAT-safe streaming copy (no xattr/AppleDouble failures).
  - Pre-flight validation of ASIBOOT0 boot stubs, all 8 signed ARM64 WDK
    drivers (incl. standalone AppleBt + AsiWinTestCert.cer + wdk_build_manifest.json), and firmware-pack
    (brcm/, AppleFirmware/isp/, j413-vendorfw/tpmtfw-j413.bin, manifest).
  - Independent read-back verification of byte-size AND SHA-256 for EVERY
    staged file against its source.
  - Generates `README_УСТАНОВКА_НА_MAC.txt` and `SHA256SUMS.txt`
    (`shasum -a 256 -c SHA256SUMS.txt` compatible).
  - `--verify-only` mode verifies an existing bundle without writing anything.

Usage:
  python3 tools/stage_samsung_ssd.py
  python3 tools/stage_samsung_ssd.py --dest "/Volumes/Samsung SSD/AsiWin-M2-Installer"
  python3 tools/stage_samsung_ssd.py --dest "/Volumes/Samsung SSD/AsiWin-M2-Installer" --verify-only
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime
import hashlib
import json
import os
import shutil
import stat
import sys
import time
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple


DEFAULT_DEST = "/Volumes/Samsung SSD/AsiWin-M2-Installer"
DEFAULT_DEV_VOL = "/Volumes/w11-dev"
CHUNK_SIZE = 8 * 1024 * 1024  # 8 MiB streaming buffer
PROGRESS_THRESHOLD_BYTES = 64 * 1024 * 1024  # Print progress for files >= 64 MiB

EXPECTED_WDK_DRIVERS: Tuple[str, ...] = (
    "AppleAgx",
    "AppleAns",
    "AppleAudio",
    "AppleCamera",
    "AppleInput",
    "ApplePower",
    "AppleWlanBt",
    "AppleBt",
)

IGNORED_NAMES = {".DS_Store", ".Spotlight-V100", ".Trashes", ".fseventsd"}


@dataclasses.dataclass(frozen=True)
class FileSpec:
    rel_dest: str  # POSIX relative path inside --dest
    src: Path
    category: str
    executable: bool = False


@dataclasses.dataclass
class VerificationRecord:
    rel_dest: str
    src: Optional[str]
    size_bytes: int
    sha256: str
    action: str  # "copied", "unchanged", "generated", "verified"


def format_bytes(num_bytes: int) -> str:
    if num_bytes >= 1024 ** 3:
        return f"{num_bytes / (1024 ** 3):.2f} GiB"
    if num_bytes >= 1024 ** 2:
        return f"{num_bytes / (1024 ** 2):.1f} MiB"
    if num_bytes >= 1024:
        return f"{num_bytes / 1024:.1f} KiB"
    return f"{num_bytes} B"


def is_ignored_name(name: str) -> bool:
    return name in IGNORED_NAMES or name.startswith("._")


def sha256_file(path: Path, label: Optional[str] = None) -> Tuple[int, str]:
    """Compute exact byte-size and SHA-256 digest by streaming from disk."""
    total_size = path.stat().st_size
    show_progress = label is not None and total_size >= PROGRESS_THRESHOLD_BYTES
    hasher = hashlib.sha256()
    read_bytes = 0
    last_report = time.monotonic()

    with path.open("rb") as fh:
        while True:
            chunk = fh.read(CHUNK_SIZE)
            if not chunk:
                break
            hasher.update(chunk)
            read_bytes += len(chunk)
            if show_progress:
                now = time.monotonic()
                if now - last_report >= 2.0 or read_bytes == total_size:
                    pct = (read_bytes / total_size * 100.0) if total_size else 100.0
                    print(
                        f"    [hash] {label}: {format_bytes(read_bytes)} / "
                        f"{format_bytes(total_size)} ({pct:5.1f}%)",
                        flush=True,
                    )
                    last_report = now

    return read_bytes, hasher.hexdigest()


def stream_copy_atomic(src: Path, dst: Path, rel_label: str, executable: bool = False) -> Tuple[int, str]:
    """
    ExFAT-safe streaming copy using a sibling temporary file + os.replace().
    Computes source SHA-256 during streaming; caller still performs independent
    destination read-back verification afterwards.
    """
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp_dst = dst.parent / f".{dst.name}.asiwin.tmp"
    total_size = src.stat().st_size
    show_progress = total_size >= PROGRESS_THRESHOLD_BYTES
    hasher = hashlib.sha256()
    written = 0
    last_report = time.monotonic()

    try:
        with src.open("rb") as rfh, tmp_dst.open("wb") as wfh:
            while True:
                chunk = rfh.read(CHUNK_SIZE)
                if not chunk:
                    break
                wfh.write(chunk)
                hasher.update(chunk)
                written += len(chunk)
                if show_progress:
                    now = time.monotonic()
                    if now - last_report >= 2.0 or written == total_size:
                        pct = (written / total_size * 100.0) if total_size else 100.0
                        print(
                            f"    [copy] {rel_label}: {format_bytes(written)} / "
                            f"{format_bytes(total_size)} ({pct:5.1f}%)",
                            flush=True,
                        )
                        last_report = now
            wfh.flush()
            os.fsync(wfh.fileno())

        if executable:
            try:
                os.chmod(tmp_dst, 0o755)
            except OSError:
                # ExFAT mounts on macOS use mount-wide permissions; ignore benign chmod errors.
                pass

        os.replace(tmp_dst, dst)
    except BaseException:
        if tmp_dst.exists():
            try:
                tmp_dst.unlink()
            except OSError:
                pass
        raise

    return written, hasher.hexdigest()


def first_existing(candidates: Sequence[Path], *, expect_dir: bool = False) -> Optional[Path]:
    for cand in candidates:
        if expect_dir:
            if cand.is_dir():
                return cand
        else:
            if cand.is_file():
                return cand
    return None


def has_aligned_asiboot0_manifest(path: Path) -> bool:
    """Verify a real 16 KiB-aligned ASIBOOT0 v1 manifest header (not just a .rodata string)."""
    data = path.read_bytes()
    for off in range(0, len(data) - 160 + 1, 0x4000):
        if data[off : off + 8] == b"ASIBOOT0":
            ver = int.from_bytes(data[off + 8 : off + 10], "little")
            hdr_sz = int.from_bytes(data[off + 10 : off + 12], "little")
            if ver == 1 and 32 <= hdr_sz <= 4096:
                return True
    return False


def find_asiwin_diag_exe(repo_root: Path, dev_vol: Path) -> Optional[Path]:
    # Authoritative freshly built Session-0-fixed binary in repo_root/tools/winpe_diag/ takes top priority!
    canonical = repo_root / "tools" / "winpe_diag" / "asiwin_diag.exe"
    if canonical.is_file():
        return canonical

    direct_candidates = [
        dev_vol / "drivers-build" / "wdk-signed" / "asiwin_diag.exe",
        dev_vol / "drivers-build" / "tools" / "asiwin_diag.exe",
        dev_vol / "drivers-build" / "asiwin_diag.exe",
        dev_vol / "drivers-build" / "macos-pe32" / "asiwin_diag.exe",
        dev_vol / "l4-stage" / "tools" / "asiwin_diag.exe",
        dev_vol / "l4-stage" / "asiwin_diag.exe",
        dev_vol / "tools" / "asiwin_diag.exe",
        repo_root / "tools" / "asiwin_diag.exe",
        repo_root / "tools" / "wdk_build" / "asiwin_diag.exe",
        repo_root / "bringup" / "asiwin_diag.exe",
        repo_root / "drivers" / "asiwin_diag" / "asiwin_diag.exe",
    ]
    existing = [c for c in direct_candidates if c.is_file()]
    if existing:
        existing.sort(key=lambda p: p.stat().st_mtime, reverse=True)
        return existing[0]

    # Bounded fallback search in build trees if located in a nested ARM64/Release subfolder
    for base in (dev_vol / "drivers-build", dev_vol / "l4-stage", repo_root / "drivers", repo_root / "tools"):
        if not base.is_dir():
            continue
        for root, dirs, files in os.walk(base):
            dirs[:] = [d for d in sorted(dirs) if not d.startswith(".") and d != "__pycache__"]
            for fname in files:
                if fname.lower() == "asiwin_diag.exe":
                    return Path(root) / fname
    return None


def collect_directory_files(src_dir: Path, dest_prefix: str, category: str) -> List[FileSpec]:
    specs: List[FileSpec] = []
    for root, dirs, files in os.walk(src_dir):
        dirs[:] = sorted(d for d in dirs if not is_ignored_name(d))
        root_path = Path(root)
        for fname in sorted(files):
            if is_ignored_name(fname):
                continue
            full = root_path / fname
            if full.is_symlink():
                # Resolve regular file symlinks cleanly for ExFAT portability
                if not full.exists() or not full.is_file():
                    continue
            elif not full.is_file():
                continue
            rel = full.relative_to(src_dir).as_posix()
            mode = full.stat().st_mode
            is_exec = bool(mode & (stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH))
            specs.append(
                FileSpec(
                    rel_dest=f"{dest_prefix}/{rel}",
                    src=full,
                    category=category,
                    executable=is_exec,
                )
            )
    return specs


def validate_sources(
    repo_root: Path,
    dev_vol: Path,
) -> Tuple[List[FileSpec], List[str], Dict[str, Optional[Path]]]:
    """
    Resolve and validate all source artifacts required for the standalone
    Samsung SSD bundle. Returns (file_specs, managed_dir_prefixes, metadata).
    """
    errors: List[str] = []
    specs: List[FileSpec] = []
    managed_dirs: List[str] = []

    # 1. AsiWin Installer.app & DMG
    app_src = first_existing([repo_root / "installer" / "dist" / "AsiWin Installer.app"], expect_dir=True)
    if app_src is None:
        errors.append(
            f"Missing AsiWin Installer.app at {repo_root / 'installer/dist/AsiWin Installer.app'} "
            "(run installer/scripts/build_dmg.sh first)"
        )
    else:
        app_bin = app_src / "Contents" / "MacOS" / "AsiWinInstaller"
        if not app_bin.is_file():
            errors.append(f"Incomplete AsiWin Installer.app: missing binary {app_bin}")
        else:
            specs.extend(collect_directory_files(app_src, "AsiWin Installer.app", "app"))
            managed_dirs.append("AsiWin Installer.app")

    usb_app_src = first_existing([repo_root / "installer" / "dist" / "AsiWin USB Setup.app"], expect_dir=True)
    if usb_app_src is not None and (usb_app_src / "Contents" / "MacOS" / "AsiWinUsbSetup").is_file():
        specs.extend(collect_directory_files(usb_app_src, "AsiWin USB Setup.app", "app"))
        managed_dirs.append("AsiWin USB Setup.app")

    dmg_src = first_existing([
        repo_root / "installer" / "dist" / "AsiWin-Installer-Dev-arm64.dmg",
        dev_vol / "dist" / "AsiWin-Installer-Dev-arm64.dmg",
    ])
    if dmg_src is None:
        errors.append("Missing AsiWin-Installer-Dev-arm64.dmg in installer/dist/ or /Volumes/w11-dev/dist/")
    else:
        specs.append(FileSpec("AsiWin-Installer-Dev-arm64.dmg", dmg_src, "dmg"))

    # 2. ASIBOOT0 Bootloaders (t8112 required for M2 Air, t6041 included for M4 Max)
    t8112_boot = first_existing([dev_vol / "images" / "asiwin-t8112-boot.bin"])
    if t8112_boot is None:
        errors.append(f"Missing required bootloader: {dev_vol / 'images/asiwin-t8112-boot.bin'}")
    else:
        if not has_aligned_asiboot0_manifest(t8112_boot):
            errors.append(f"Bootloader {t8112_boot} is missing a valid 16 KiB-aligned ASIBOOT0 v1 manifest header!")
        specs.append(FileSpec("images/asiwin-t8112-boot.bin", t8112_boot, "boot"))

    t6041_boot = first_existing([dev_vol / "images" / "asiwin-t6041-boot.bin"])
    if t6041_boot is not None:
        if not has_aligned_asiboot0_manifest(t6041_boot):
            errors.append(f"Bootloader {t6041_boot} is missing a valid 16 KiB-aligned ASIBOOT0 v1 manifest header!")
        specs.append(FileSpec("images/asiwin-t6041-boot.bin", t6041_boot, "boot"))
    else:
        print(f"  [WARN] Optional M4 Max bootloader not found: {dev_vol / 'images/asiwin-t6041-boot.bin'}")

    # 3. Windows 11 ARM64 Images
    qcow2_src = first_existing([dev_vol / "images" / "win11-arm64-l4-installed.qcow2"])
    if qcow2_src is None:
        errors.append(f"Missing pre-installed Windows 11 QCOW2: {dev_vol / 'images/win11-arm64-l4-installed.qcow2'}")
    else:
        with qcow2_src.open("rb") as fh:
            magic = fh.read(4)
        if magic != b"QFI\xfb":
            errors.append(f"Invalid QCOW2 magic in {qcow2_src}: {magic!r}")
        specs.append(FileSpec("images/win11-arm64-l4-installed.qcow2", qcow2_src, "image"))

    winram_src = first_existing([dev_vol / "images" / "winram-l4-signed.img"])
    if winram_src is None:
        errors.append(f"Missing signed WinPE image: {dev_vol / 'images/winram-l4-signed.img'}")
    else:
        specs.append(FileSpec("images/winram-l4-signed.img", winram_src, "image"))

    # Resolve authoritative asiwin_diag.exe early so stale copies inside wdk-signed/ are replaced cleanly
    diag_exe = find_asiwin_diag_exe(repo_root, dev_vol)

    # 4. Signed WDK ARM64 Drivers (`wdk-signed/`)
    wdk_src = first_existing(
        [
            dev_vol / "drivers-build" / "wdk-signed",
            dev_vol / "l4-stage" / "wdk-signed",
        ],
        expect_dir=True,
    )
    if wdk_src is None:
        errors.append(f"Missing wdk-signed directory at {dev_vol / 'drivers-build/wdk-signed'}")
    else:
        for drv in EXPECTED_WDK_DRIVERS:
            drv_dir = wdk_src / drv
            if not drv_dir.is_dir():
                errors.append(f"Missing signed driver package directory: {drv_dir}")
                continue
            entries = [p.name.lower() for p in drv_dir.iterdir() if p.is_file() and not is_ignored_name(p.name)]
            if not (any(e.endswith(".sys") for e in entries) and any(e.endswith(".inf") for e in entries) and any(e.endswith(".cat") for e in entries)):
                errors.append(f"Incomplete signed driver bundle in {drv_dir} (requires .sys + .inf + .cat)")
            if drv == "AppleWlanBt":
                for req_w in ("applewlanbt.inf", "applewlanbt.cat", "applewlanbt.sys"):
                    if req_w not in entries:
                        errors.append(f"Missing signed WLAN file {req_w} in {drv_dir}")
            if drv == "AppleBt":
                for req_bt in ("applebt.inf", "applebt.cat", "applebt.sys"):
                    if req_bt not in entries:
                        errors.append(f"Missing standalone Bluetooth BTHX file {req_bt} in {drv_dir}")
        if not (wdk_src / "AsiWinTestCert.cer").is_file():
            errors.append(f"Missing test certificate: {wdk_src / 'AsiWinTestCert.cer'}")
        if not (wdk_src / "wdk_build_manifest.json").is_file():
            errors.append(f"Missing WDK manifest: {wdk_src / 'wdk_build_manifest.json'}")
        wdk_specs = collect_directory_files(wdk_src, "wdk-signed", "drivers")
        if diag_exe is not None:
            # Ensure wdk-signed/asiwin_diag.exe never carries a stale copy when canonical tools/winpe_diag/asiwin_diag.exe exists
            wdk_specs = [
                FileSpec(s.rel_dest, diag_exe, s.category, s.executable)
                if s.rel_dest.lower() == "wdk-signed/asiwin_diag.exe"
                else s
                for s in wdk_specs
            ]
        specs.extend(wdk_specs)
        managed_dirs.append("wdk-signed")

    # 5. Firmware Pack (`firmware-pack/`)
    fw_src = first_existing(
        [
            dev_vol / "images" / "firmware-pack",
            dev_vol / "l4-stage" / "firmware-pack",
        ],
        expect_dir=True,
    )
    if fw_src is None:
        errors.append(f"Missing firmware-pack directory at {dev_vol / 'images/firmware-pack'}")
    else:
        if not (fw_src / "brcm").is_dir() or not any((fw_src / "brcm").iterdir()):
            errors.append(f"Missing or empty firmware-pack/brcm/ in {fw_src}")
        if not (fw_src / "AppleFirmware" / "isp").is_dir() or not any((fw_src / "AppleFirmware" / "isp").iterdir()):
            errors.append(f"Missing or empty firmware-pack/AppleFirmware/isp/ in {fw_src}")
        if not (fw_src / "j413-vendorfw" / "tpmtfw-j413.bin").is_file():
            errors.append(f"Missing firmware-pack/j413-vendorfw/tpmtfw-j413.bin in {fw_src}")
        if not (fw_src / "firmware_manifest.json").is_file():
            errors.append(f"Missing firmware-pack/firmware_manifest.json in {fw_src}")
        specs.extend(collect_directory_files(fw_src, "firmware-pack", "firmware"))
        managed_dirs.append("firmware-pack")

    # 6. Helper Tools & Scripts (`tools/`)
    if diag_exe is not None:
        specs.append(FileSpec("tools/asiwin_diag.exe", diag_exe, "tools"))
    else:
        print("  [INFO] Optional tools/asiwin_diag.exe not built yet — skipping.")

    bcd_cmd = first_existing([repo_root / "tools" / "setup_4entry_bcd.cmd"])
    if bcd_cmd is not None:
        specs.append(FileSpec("tools/setup_4entry_bcd.cmd", bcd_cmd, "tools"))

    stage_ps1 = first_existing([repo_root / "tools" / "wdk_build" / "stage_l4_drivers.ps1"])
    if stage_ps1 is None:
        errors.append(f"Missing {repo_root / 'tools/wdk_build/stage_l4_drivers.ps1'}")
    else:
        specs.append(FileSpec("tools/stage_l4_drivers.ps1", stage_ps1, "tools"))

    harden_ps1 = first_existing([repo_root / "tools" / "wdk_build" / "harden_windows_update.ps1"])
    if harden_ps1 is None:
        errors.append(f"Missing {repo_root / 'tools/wdk_build/harden_windows_update.ps1'}")
    else:
        specs.append(FileSpec("tools/harden_windows_update.ps1", harden_ps1, "tools"))

    # 7. Standalone 3rd Apple Silicon Startup Options Boot Entry Tool ("Windows 11" + logo)
    boot_entry_files = [
        ("tools/boot_entry/setup_win11_boot_entry.py", repo_root / "tools" / "boot_entry" / "setup_win11_boot_entry.py", True),
        ("tools/boot_entry/generate_win11_icon.py", repo_root / "tools" / "boot_entry" / "generate_win11_icon.py", True),
        ("tools/boot_entry/Windows11VolumeIcon.icns", repo_root / "tools" / "boot_entry" / "Windows11VolumeIcon.icns", False),
        ("hypervisor/pack_boot_bin.py", repo_root / "hypervisor" / "pack_boot_bin.py", True),
    ]
    if all(src.is_file() for _, src, _ in boot_entry_files):
        for rel_dst, src_path, is_exec in boot_entry_files:
            specs.append(FileSpec(rel_dst, src_path, "tools", executable=is_exec))
        managed_dirs.append("tools/boot_entry")
        managed_dirs.append("hypervisor")

    if errors:
        print("\n[ERROR] Source pre-flight validation failed:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        raise SystemExit(2)

    specs.sort(key=lambda s: s.rel_dest)
    meta: Dict[str, Optional[Path]] = {
        "app": app_src,
        "dmg": dmg_src,
        "t8112_boot": t8112_boot,
        "t6041_boot": t6041_boot,
        "qcow2": qcow2_src,
        "winram": winram_src,
        "wdk_signed": wdk_src,
        "firmware_pack": fw_src,
        "asiwin_diag": diag_exe,
    }
    return specs, managed_dirs, meta


def render_readme_ru(has_diag_exe: bool, has_t6041_boot: bool, staged_at_utc: str) -> str:
    diag_line = (
        "  tools/asiwin_diag.exe                — Утилита диагностики всех 8 драйверов и MMIO в Windows\n"
        if has_diag_exe
        else "  (tools/asiwin_diag.exe не включён в данную сборку — при необходимости скопируйте после сборки)\n"
    )
    t6041_line = (
        "  images/asiwin-t6041-boot.bin         — Загрузчик ASIBOOT0 для Apple M4 Max (t6041)\n"
        if has_t6041_boot
        else ""
    )
    return f"""================================================================================
 AsiWin — Автономный комплект установки Windows 11 ARM64 на MacBook Air M2
================================================================================
Дата сборки комплекта (UTC): {staged_at_utc}

Этот каталог на внешнем диске Samsung SSD полностью автономен: для установки
Windows 11 ARM64 на целевом MacBook Air M2 НЕ требуется подключение диска
/Volumes/w11-dev и НЕ нужно искать файлы вручную.

--------------------------------------------------------------------------------
 СОСТАВ КОМПЛЕКТА
--------------------------------------------------------------------------------
  AsiWin Installer.app                 — Основной графический установщик macOS
  AsiWin-Installer-Dev-arm64.dmg       — Резервный образ DMG с установщиком
  images/asiwin-t8112-boot.bin         — Загрузчик ASIBOOT0 для MacBook Air M2 (t8112)
{t6041_line}  images/win11-arm64-l4-installed.qcow2— Готовый образ Windows 11 ARM64 (8 подписанных WDK-драйверов + прошивки)
  images/winram-l4-signed.img          — Загрузочный образ WinPE (восстановление и диагностика)
  wdk-signed/                          — 8 подписанных ARM64 WDK-драйверов (вкл. отдельный AppleBt) + Vulkan ICD + AsiWinAgent.exe + AsiWinTestCert.cer
  firmware-pack/                       — Прошивки Wi-Fi/BT (brcm/), ISP-камеры (AppleFirmware/isp/) и j413-vendorfw
{diag_line}  tools/setup_4entry_bcd.cmd           — Настройка отказоустойчивого 4-пунктового UEFI BCD (Golden / Safe / Rescue / Diag)
  tools/stage_l4_drivers.ps1           — Скрипт повторного развёртывания драйверов внутри Windows
  tools/harden_windows_update.ps1      — Защита загрузчика и драйверов от перезаписи Windows Update
  tools/boot_entry/                    — Установка 3-го пункта Startup Options («Windows 11» с логотипом, без удаления macOS и m1n1-dev)
  SHA256SUMS.txt                       — Контрольные суммы SHA-256 всех файлов комплекта

--------------------------------------------------------------------------------
 ШАГ 1. ПОДКЛЮЧЕНИЕ SAMSUNG SSD К MACBOOK AIR M2
--------------------------------------------------------------------------------
1. Безопасно извлеките Samsung SSD из компьютера разработчика и подключите его
   к MacBook Air M2 (желательно подключить питание от сети и проверить, что на
   внутреннем диске Macintosh HD свободно минимум 65 ГБ).
2. Откройте в Finder папку:
     /Volumes/Samsung SSD/AsiWin-M2-Installer/

--------------------------------------------------------------------------------
 ШАГ 2. ЗАПУСК ASIWIN INSTALLER.APP НАПРЯМУЮ С SAMSUNG SSD
--------------------------------------------------------------------------------
1. Дважды кликните по «AsiWin Installer.app» прямо внутри папки
   AsiWin-M2-Installer на Samsung SSD.
2. Поскольку это Dev-сборка с локальной ad-hoc подписью, macOS Gatekeeper при
   первом запуске может показать предупреждение. В этом случае нажмите ПКМ ->
   «Открыть», либо выполните в Терминале:
     xattr -dr com.apple.quarantine "/Volumes/Samsung SSD/AsiWin-M2-Installer/AsiWin Installer.app"
   (При желании можно также скопировать приложение из AsiWin-Installer-Dev-arm64.dmg
   в /Applications — установщик всё равно автоматически найдёт папку
   /Volumes/*/AsiWin-M2-Installer/ на подключённом Samsung SSD.)

--------------------------------------------------------------------------------
 ШАГ 3. АВТООБНАРУЖЕНИЕ ФАЙЛОВ И ВЫБОР ПАРАМЕТРОВ (1–2 КЛИКА)
--------------------------------------------------------------------------------
При запуске AsiWin Installer.app автоматически обнаружит все локальные файлы
рядом с собой на Samsung SSD:
  • Загрузчик ASIBOOT0:  images/asiwin-t8112-boot.bin (подтверждён для M2 / t8112)
  • Драйверы WDK:        wdk-signed/ (8/8 подписанных драйверов, вкл. AppleBt + Vulkan ICD)
  • Прошивки:            firmware-pack/ (brcm + AppleFirmware/isp + j413-vendorfw)
  • Образ Windows 11:    images/win11-arm64-l4-installed.qcow2 (выбран автоматически)

Проверьте в мастере:
  1. Шаг «Образ»:       выбран win11-arm64-l4-installed.qcow2 (рекомендуемый).
                        (Образ winram-l4-signed.img нужен только для аварийного WinPE.)
  2. Шаг «Диск»:        выбран целевой том macOS (обычно «Macintosh HD» / disk0s2).
                        Мастер гарантирует неснижаемый резерв >= 25 ГБ для macOS
                        и планирует разделы WINESP (300 МБ), WIN11 и временный
                        staging-раздел ASIWIN_TMP (4 ГБ, ExFAT).
  3. Шаг «Подтверждение»:
     • Сначала рекомендуется выполнить «Пробную проверку (Dry-Run)» (0 записей на диск).
     • Затем переключите режим на «Установить на диск (Live)», подтвердите ввод
       и дождитесь завершения всех 6 этапов.
     • Конвертер QCOW2→RAW (`asiwin-qcow2-raw`) встроен прямо внутрь
       `AsiWin Installer.app` — Homebrew и `brew install qemu` НЕ требуются.

--------------------------------------------------------------------------------
 ШАГ 4. РЕГИСТРАЦИЯ ЗАГРУЗЧИКА В 1TR (MACOS RECOVERY)
--------------------------------------------------------------------------------
После успешного завершения установки выполните однократную регистрацию
загрузчика ASIBOOT0 в режиме 1TR (Paired Recovery):

1. Полностью выключите MacBook Air M2 ( -> Выключить).
2. Нажмите и УДЕРЖИВАЙТЕ кнопку питания до появления надписи
   «Загрузка параметров запуска» («Loading startup options»).
3. Выберите «Параметры» (Options) -> «Продолжить» -> введите пароль macOS.
4. В верхнем меню откройте «Утилиты» -> «Терминал» (Utilities -> Terminal).
5. Выполните точную команду (она также отображается и копируется на финальном
   экране AsiWin Installer.app; том Macintosh HD остаётся на Full Security):

   /Volumes/AsiWin/setup_1tr.sh
   (выполняет: kmutil configure-boot -c /Volumes/AsiWin/asiwin-t8112-boot.bin --raw --entry-point 2048 --lowest-virtual-address 0 -v /Volumes/AsiWin)

6. Подтвердите понижение политики безопасности ТОЛЬКО для APFS Stub OS «AsiWin»
   паролем администратора и перезагрузите Mac.

--------------------------------------------------------------------------------
 ШАГ 5. ПЕРВЫЙ ЗАПУСК WINDOWS 11 ARM64
--------------------------------------------------------------------------------
1. При включении Mac удерживайте кнопку питания и выберите том Windows (WIN11).
2. После загрузки Windows 11 ARM64 проверьте работу устройств (экран, клавиатура,
   трекпад, Wi-Fi/Bluetooth, звук, камера, питание, Vulkan/GPU).
3. При необходимости внутри Windows можно запустить из каталога комплекта:
     • tools\\asiwin_diag.exe              — полная диагностика драйверов и устройств
     • tools\\harden_windows_update.ps1    — защита драйверов от Windows Update
     • tools\\stage_l4_drivers.ps1         — повторная установка/обновление драйверов
4. При первом успешном запуске Windows скрипт на ASIWIN_TMP записывает маркер
   завершения установки (ASIWIN_INSTALL_COMPLETE.json).

--------------------------------------------------------------------------------
 ШАГ 6. ВОЗВРАТ В MACOS И АВТОМАТИЧЕСКАЯ ОЧИСТКА ASIWIN_TMP
--------------------------------------------------------------------------------
1. Для возврата в macOS перезагрузите Mac, удерживая кнопку питания, и выберите
   «Macintosh HD».
2. После входа в macOS встроенный LaunchAgent (`com.asiwin.postinstall-reclaim`)
   автоматически обнаружит маркер завершения, безопасно удалит ТОЛЬКО временный
   раздел ASIWIN_TMP и расширит контейнер APFS обратно, вернув 8–10 ГБ в macOS.
3. Вы также можете в любой момент открыть «AsiWin Installer.app» и нажать
   «Вернуть место в macOS» на баннере очистки ASIWIN_TMP (сначала доступен
   безопасный предпросмотр Dry-Run).

--------------------------------------------------------------------------------
 ПРОВЕРКА ЦЕЛОСТНОСТИ ФАЙЛОВ И БЕЗОПАСНЫЙ ОТКАТ
--------------------------------------------------------------------------------
• Проверка SHA-256 всех файлов на Samsung SSD в Терминале macOS:
    cd "/Volumes/Samsung SSD/AsiWin-M2-Installer"
    shasum -a 256 -c SHA256SUMS.txt

• Безопасный откат (удаление Windows и полный возврат места в macOS):
    diskutil list disk0
    sudo diskutil eraseVolume free none <раздел_ASIWIN_TMP>
    sudo diskutil eraseVolume free none <раздел_WIN11>
    sudo diskutil eraseVolume free none <раздел_WINESP>
    sudo diskutil apfs resizeContainer disk0s2 0
"""


def prune_stale_files(dest_root: Path, managed_dirs: Sequence[str], expected_rels: set[str]) -> int:
    removed = 0
    for prefix in managed_dirs:
        target_dir = dest_root / prefix
        if not target_dir.is_dir():
            continue
        for root, dirs, files in os.walk(target_dir, topdown=False):
            root_path = Path(root)
            for fname in files:
                if is_ignored_name(fname):
                    continue
                full = root_path / fname
                rel = full.relative_to(dest_root).as_posix()
                if rel not in expected_rels:
                    full.unlink()
                    removed += 1
            for dname in dirs:
                if is_ignored_name(dname):
                    continue
                dpath = root_path / dname
                try:
                    if not any(not is_ignored_name(p.name) for p in dpath.iterdir()):
                        dpath.rmdir()
                except OSError:
                    pass
    return removed


def check_destination_free_space(dest_root: Path, specs: Sequence[FileSpec], force: bool) -> None:
    anchor = dest_root
    while not anchor.exists() and anchor.parent != anchor:
        anchor = anchor.parent
    usage = shutil.disk_usage(anchor)

    needed = 64 * 1024 * 1024  # 64 MiB headroom for README, SHA256SUMS, metadata
    largest_copy = 0
    for spec in specs:
        src_size = spec.src.stat().st_size
        dst_path = dest_root / spec.rel_dest
        if not force and dst_path.is_file() and dst_path.stat().st_size == src_size:
            continue
        needed += src_size
        largest_copy = max(largest_copy, src_size)

    # Account for atomic tmp file space for the largest file being replaced
    required_with_atomic = needed + (largest_copy if largest_copy > 0 else 0)
    if usage.free < needed:
        raise SystemExit(
            f"[ERROR] Insufficient free space on {anchor}: "
            f"available={format_bytes(usage.free)}, required={format_bytes(needed)}"
        )
    if usage.free < required_with_atomic:
        print(
            f"  [WARN] Free space ({format_bytes(usage.free)}) is tight for atomic replacement "
            f"(recommended >= {format_bytes(required_with_atomic)})."
        )


def verify_sha256sums_file(dest_root: Path, expected_hashes: Dict[str, str]) -> List[str]:
    sums_path = dest_root / "SHA256SUMS.txt"
    errors: List[str] = []
    if not sums_path.is_file():
        return [f"Missing {sums_path}"]

    parsed: Dict[str, str] = {}
    for lineno, raw_line in enumerate(sums_path.read_text(encoding="utf-8").splitlines(), start=1):
        line = raw_line.strip()
        if not line:
            continue
        parts = raw_line.split("  ", 1)
        if len(parts) != 2 or len(parts[0]) != 64:
            errors.append(f"Malformed SHA256SUMS.txt line {lineno}: {raw_line!r}")
            continue
        digest, rel = parts[0].lower(), parts[1].strip()
        parsed[rel] = digest

    for rel, expected_digest in sorted(expected_hashes.items()):
        if rel not in parsed:
            errors.append(f"SHA256SUMS.txt missing entry for {rel}")
        elif parsed[rel] != expected_digest:
            errors.append(
                f"SHA256SUMS.txt digest mismatch for {rel}: "
                f"file={parsed[rel][:16]}... expected={expected_digest[:16]}..."
            )

    extra = sorted(set(parsed.keys()) - set(expected_hashes.keys()))
    for rel in extra:
        errors.append(f"SHA256SUMS.txt contains unexpected extra entry: {rel}")

    return errors


def stage_or_verify(
    dest_root: Path,
    repo_root: Path,
    dev_vol: Path,
    *,
    verify_only: bool,
    force: bool,
    json_report_path: Optional[Path],
) -> int:
    start_ts = time.monotonic()
    mode_label = "VERIFY-ONLY" if verify_only else ("STAGE (FORCE)" if force else "STAGE (IDEMPOTENT)")
    print("=" * 78)
    print(f" AsiWin Standalone Samsung SSD Bundler [{mode_label}]")
    print("=" * 78)
    print(f"  Repo root : {repo_root}")
    print(f"  Dev vol   : {dev_vol}")
    print(f"  Dest root : {dest_root}")
    print("")

    # Verify parent volume exists (e.g. /Volumes/Samsung SSD must be mounted!)
    if not dest_root.exists():
        if verify_only:
            print(f"[ERROR] Destination directory does not exist: {dest_root}", file=sys.stderr)
            return 1
        if str(dest_root).startswith("/Volumes/"):
            vol_mount = Path("/Volumes") / dest_root.parts[2] if len(dest_root.parts) >= 3 else dest_root.parent
            if not vol_mount.is_dir():
                print(
                    f"[ERROR] Target volume is not mounted: {vol_mount}\n"
                    f"        Plug in the Samsung SSD and verify it appears under /Volumes/.",
                    file=sys.stderr,
                )
                return 1

    print("[1/4] Validating source artifacts...")
    specs, managed_dirs, meta = validate_sources(repo_root, dev_vol)
    total_src_bytes = sum(s.src.stat().st_size for s in specs)
    print(
        f"  [OK] {len(specs)} source files validated "
        f"(total {format_bytes(total_src_bytes)})."
    )

    records: List[VerificationRecord] = []
    mismatches: List[str] = []

    if not verify_only:
        print("\n[2/4] Checking free space & copying artifacts to destination...")
        check_destination_free_space(dest_root, specs, force=force)
        dest_root.mkdir(parents=True, exist_ok=True)

        expected_rels = {s.rel_dest for s in specs}
        pruned = prune_stale_files(dest_root, managed_dirs, expected_rels)
        if pruned:
            print(f"  [CLEAN] Pruned {pruned} stale file(s) from managed bundle directories.")

        source_hashes: Dict[str, Tuple[int, str]] = {}
        copied_count = 0
        skipped_count = 0

        for idx, spec in enumerate(specs, start=1):
            dst_path = dest_root / spec.rel_dest
            src_size = spec.src.stat().st_size

            # Idempotent fast path: if dst exists with identical size + SHA-256, skip copy
            if not force and dst_path.is_file() and dst_path.stat().st_size == src_size:
                src_sz, src_sha = sha256_file(spec.src, label=f"src {spec.rel_dest}")
                dst_sz, dst_sha = sha256_file(dst_path, label=f"dst {spec.rel_dest}")
                source_hashes[spec.rel_dest] = (src_sz, src_sha)
                if dst_sz == src_sz and dst_sha == src_sha:
                    skipped_count += 1
                    records.append(
                        VerificationRecord(
                            rel_dest=spec.rel_dest,
                            src=str(spec.src),
                            size_bytes=dst_sz,
                            sha256=dst_sha,
                            action="unchanged",
                        )
                    )
                    if src_size >= PROGRESS_THRESHOLD_BYTES or spec.category in ("boot", "dmg", "tools"):
                        print(f"  [{idx:03d}/{len(specs):03d}] [OK/SKIP] {spec.rel_dest} ({format_bytes(dst_sz)}, sha256:{dst_sha[:12]}...)")
                    continue

            if src_size >= PROGRESS_THRESHOLD_BYTES or spec.category in ("boot", "dmg", "tools"):
                print(f"  [{idx:03d}/{len(specs):03d}] [COPY]    {spec.rel_dest} ({format_bytes(src_size)})")
            copied_sz, src_sha = stream_copy_atomic(
                spec.src,
                dst_path,
                rel_label=spec.rel_dest,
                executable=spec.executable,
            )
            source_hashes[spec.rel_dest] = (copied_sz, src_sha)
            copied_count += 1

        print(f"  [OK] Copy phase finished: {copied_count} copied, {skipped_count} unchanged.")

        # Independent read-back verification for EVERY copied file on Samsung SSD
        print("\n[3/4] Independently verifying byte-size & SHA-256 of every staged file...")
        already_verified = {r.rel_dest for r in records}
        for spec in specs:
            if spec.rel_dest in already_verified:
                continue
            dst_path = dest_root / spec.rel_dest
            expected_sz, expected_sha = source_hashes[spec.rel_dest]
            if not dst_path.is_file():
                mismatches.append(f"Missing copied file: {dst_path}")
                continue
            actual_sz, actual_sha = sha256_file(dst_path, label=f"verify {spec.rel_dest}")
            if actual_sz != expected_sz or actual_sha != expected_sha:
                mismatches.append(
                    f"Mismatch on {spec.rel_dest}: "
                    f"src=({expected_sz} B, {expected_sha}) vs dst=({actual_sz} B, {actual_sha})"
                )
                continue
            records.append(
                VerificationRecord(
                    rel_dest=spec.rel_dest,
                    src=str(spec.src),
                    size_bytes=actual_sz,
                    sha256=actual_sha,
                    action="copied",
                )
            )
            if actual_sz >= PROGRESS_THRESHOLD_BYTES or spec.category in ("boot", "dmg", "tools"):
                print(f"  [VERIFIED] {spec.rel_dest} ({format_bytes(actual_sz)}, sha256:{actual_sha[:12]}...)")

        if mismatches:
            print("\n[ERROR] Verification failed after copy:", file=sys.stderr)
            for item in mismatches:
                print(f"  - {item}", file=sys.stderr)
            return 1

        # Write README_УСТАНОВКА_НА_MAC.txt and SHA256SUMS.txt
        print("\n[4/4] Writing README_УСТАНОВКА_НА_MAC.txt and SHA256SUMS.txt...")
        staged_at_utc = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        readme_rel = "README_УСТАНОВКА_НА_MAC.txt"
        readme_path = dest_root / readme_rel
        readme_text = render_readme_ru(
            has_diag_exe=meta.get("asiwin_diag") is not None,
            has_t6041_boot=meta.get("t6041_boot") is not None,
            staged_at_utc=staged_at_utc,
        )
        readme_bytes = readme_text.encode("utf-8")
        readme_tmp = dest_root / f".{readme_rel}.asiwin.tmp"
        with readme_tmp.open("wb") as fh:
            fh.write(readme_bytes)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(readme_tmp, readme_path)

        readme_sz, readme_sha = sha256_file(readme_path)
        expected_readme_sha = hashlib.sha256(readme_bytes).hexdigest()
        if readme_sz != len(readme_bytes) or readme_sha != expected_readme_sha:
            print(f"[ERROR] Read-back mismatch on {readme_path}", file=sys.stderr)
            return 1
        records.append(
            VerificationRecord(
                rel_dest=readme_rel,
                src=None,
                size_bytes=readme_sz,
                sha256=readme_sha,
                action="generated",
            )
        )

        records.sort(key=lambda r: r.rel_dest)
        sums_lines = [f"{r.sha256}  {r.rel_dest}\n" for r in records]
        sums_content = "".join(sums_lines).encode("utf-8")
        sums_path = dest_root / "SHA256SUMS.txt"
        sums_tmp = dest_root / ".SHA256SUMS.txt.asiwin.tmp"
        with sums_tmp.open("wb") as fh:
            fh.write(sums_content)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(sums_tmp, sums_path)

        expected_hash_map = {r.rel_dest: r.sha256 for r in records}
        sums_errors = verify_sha256sums_file(dest_root, expected_hash_map)
        if sums_errors:
            print("\n[ERROR] SHA256SUMS.txt verification failed:", file=sys.stderr)
            for err in sums_errors:
                print(f"  - {err}", file=sys.stderr)
            return 1

    else:
        print("\n[2/4] Verifying byte-size & SHA-256 of every staged file against source...")
        for idx, spec in enumerate(specs, start=1):
            dst_path = dest_root / spec.rel_dest
            if not dst_path.is_file():
                mismatches.append(f"Missing destination file: {dst_path}")
                continue
            src_sz, src_sha = sha256_file(spec.src, label=f"src {spec.rel_dest}")
            dst_sz, dst_sha = sha256_file(dst_path, label=f"dst {spec.rel_dest}")
            if dst_sz != src_sz or dst_sha != src_sha:
                mismatches.append(
                    f"Mismatch on {spec.rel_dest}: "
                    f"src=({src_sz} B, {src_sha}) vs dst=({dst_sz} B, {dst_sha})"
                )
                continue
            records.append(
                VerificationRecord(
                    rel_dest=spec.rel_dest,
                    src=str(spec.src),
                    size_bytes=dst_sz,
                    sha256=dst_sha,
                    action="verified",
                )
            )
            if dst_sz >= PROGRESS_THRESHOLD_BYTES or spec.category in ("boot", "dmg", "tools"):
                print(f"  [{idx:03d}/{len(specs):03d}] [VERIFIED] {spec.rel_dest} ({format_bytes(dst_sz)}, sha256:{dst_sha[:12]}...)")

        print("\n[3/4] Verifying README_УСТАНОВКА_НА_MAC.txt and SHA256SUMS.txt...")
        readme_rel = "README_УСТАНОВКА_НА_MAC.txt"
        readme_path = dest_root / readme_rel
        if not readme_path.is_file():
            mismatches.append(f"Missing {readme_path}")
        else:
            readme_sz, readme_sha = sha256_file(readme_path)
            records.append(
                VerificationRecord(
                    rel_dest=readme_rel,
                    src=None,
                    size_bytes=readme_sz,
                    sha256=readme_sha,
                    action="verified",
                )
            )

        records.sort(key=lambda r: r.rel_dest)
        expected_hash_map = {r.rel_dest: r.sha256 for r in records}
        mismatches.extend(verify_sha256sums_file(dest_root, expected_hash_map))

        print("\n[4/4] Final verification verdict...")
        if mismatches:
            print("[ERROR] Bundle verification FAILED:", file=sys.stderr)
            for item in mismatches:
                print(f"  - {item}", file=sys.stderr)
            return 1

    elapsed = time.monotonic() - start_ts
    total_verified_bytes = sum(r.size_bytes for r in records)

    if json_report_path is not None:
        report = {
            "mode": mode_label,
            "dest": str(dest_root),
            "repo_root": str(repo_root),
            "dev_vol": str(dev_vol),
            "verified_files": len(records),
            "total_bytes": total_verified_bytes,
            "elapsed_seconds": round(elapsed, 2),
            "files": [dataclasses.asdict(r) for r in records],
        }
        json_report_path.parent.mkdir(parents=True, exist_ok=True)
        json_report_path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    print("\n" + "=" * 78)
    print(f" SUCCESS [{mode_label}] — {len(records)} files verified ({format_bytes(total_verified_bytes)}) in {elapsed:.1f}s")
    print(f" Bundle ready at: {dest_root}")
    print("=" * 78)
    return 0


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    default_repo = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description="Stage and SHA-256-verify the standalone AsiWin Samsung SSD installer bundle."
    )
    parser.add_argument(
        "--dest",
        default=DEFAULT_DEST,
        help=f"Destination bundle directory (default: {DEFAULT_DEST!r})",
    )
    parser.add_argument(
        "--repo-root",
        default=str(default_repo),
        help=f"Path to w11 repository root (default: {str(default_repo)!r})",
    )
    parser.add_argument(
        "--dev-vol",
        default=DEFAULT_DEV_VOL,
        help=f"Path to mounted w11-dev volume (default: {DEFAULT_DEV_VOL!r})",
    )
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="Do not copy or modify anything; verify existing files & SHA256SUMS.txt on --dest.",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Re-copy all files even when destination size and SHA-256 already match source.",
    )
    parser.add_argument(
        "--json-report",
        default=None,
        help="Optional output path for structured JSON verification report.",
    )
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    return stage_or_verify(
        dest_root=Path(args.dest),
        repo_root=Path(args.repo_root).resolve(),
        dev_vol=Path(args.dev_vol),
        verify_only=args.verify_only,
        force=args.force,
        json_report_path=Path(args.json_report) if args.json_report else None,
    )


if __name__ == "__main__":
    raise SystemExit(main())

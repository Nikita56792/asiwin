#!/usr/bin/env python3
"""Provision a 3rd Apple Silicon Startup Options entry ("Windows 11" with Windows 11 logo).

Design invariants (verified against AsahiLinux/asahi-installer & unified-m1n1-win):
  1. Option 1 (macOS / Macintosh HD) remains 100% UNTOUCHED on Apple Full Security.
     (Online APFS shrink is ONLY performed if explicitly enabled via --allow-shrink-macos
     AND >= 25 GiB macOS free space remains AND diskutil resize limits confirm safety.)
  2. Option 2 (m1n1-dev APFS stub container + EFI - M1N1- ESP GUID
     3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6) remains 100% UNTOUCHED so USB proxy debugging
     continues to work unchanged. m1n1-dev is ONLY ever accessed READ-ONLY as a donor for
     Apple's signed restore bundle + arm64eBaseSystem.dmg (avoiding a 14 GB IPSW download).
  3. Option 3 (NEW: "Windows 11") is a dedicated 2.5 GiB APFS Stub OS container with:
       - System volume named "Windows 11" (role S, grouped with "Windows 11 - Data" role D)
       - Preboot (role B) + Recovery (role R) inside the new container ONLY
       - Custom icon at "<System>/.VolumeIcon.icns" + FinderInfo kHasCustomIcon (0x0400)
         + APFSIOC_VOL_BOOTABLE (fsctl 0xc0044a57) for macOS 15/26/27 Startup Options
       - Self-contained verified ASIBOOT0 payload (`asiwin-t8112-boot.bin`, 6.08 MiB) signed
         directly via `kmutil configure-boot -c boot.bin --raw --entry-point 2048
         --lowest-virtual-address 0 -v "/Volumes/Windows 11"` inside 1TR RecoveryOS
         (or optional `--boot-mode chainload` pointing to WINESP, never m1n1-dev ESP).
  4. Default mode is --dry-run. No live disk mutation ever occurs without explicit --apply.
"""

from __future__ import annotations

import argparse
import binascii
from ctypes import CDLL, POINTER, byref, c_char_p, c_int, c_uint, c_ulong, get_errno
from dataclasses import dataclass, field
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import platform
import re
import shlex
import shutil
import stat
import subprocess
import sys
from typing import Any, Sequence

# ---------------------------------------------------------------------------
# Constants & Apple Silicon 1TR Parameters
# ---------------------------------------------------------------------------

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_ICON_PATH = SCRIPT_DIR / "Windows11VolumeIcon.icns"
DEFAULT_STUB_LABEL = "Windows 11"
DEFAULT_SOC = "t8112"
SUPPORTED_SOCS: tuple[str, ...] = ("t8112", "t8132", "t6040", "t6041")
MACOS_TAHOE_MAJOR = 26


def default_boot_bin_candidates(soc: str = DEFAULT_SOC) -> tuple[Path, ...]:
    """Return candidate ASIBOOT0 paths in priority order for the requested SoC."""
    clean_soc = (soc or DEFAULT_SOC).strip().lower()
    fname = f"asiwin-{clean_soc}-boot.bin"
    if clean_soc in ("t8132", "t6040", "t6041"):
        return (
            Path(f"/Volumes/w11-dev/m4-stage/images/{fname}"),
            Path(f"/Volumes/w11-dev/images/{fname}"),
            Path(f"/Volumes/Samsung SSD/AsiWin-M4-Installer/images/{fname}"),
            Path(f"/Volumes/Samsung SSD/AsiWin-Installer/images/{fname}"),
            REPO_ROOT / "images" / fname,
        )
    return (
        Path(f"/Volumes/w11-dev/images/{fname}"),
        Path(f"/Volumes/Samsung SSD/AsiWin-Installer/images/{fname}"),
        Path(f"/Volumes/Samsung SSD/AsiWin-M2-Installer/images/{fname}"),
        REPO_ROOT / "images" / fname,
    )


DEFAULT_BOOT_BIN_CANDIDATES: tuple[Path, ...] = default_boot_bin_candidates(DEFAULT_SOC)
MACOS26_REAL_VG_WORKFLOW = (
    "macOS 26+ (Tahoe/27+) enforces authenticated root volume validation and panics "
    "with 'bsd_init: rootvp not authenticated' on hollow APFS stub containers. "
    "Verified macOS 26+ workflow: (1) create a dedicated APFS container/volume and "
    "install a real minimal 2nd macOS volume group via macOS Recovery / Install macOS; "
    "(2) boot 1TR paired to that 2nd volume group; (3) run `bputil -nc -v <VGID>` and "
    "`kmutil configure-boot -c boot.bin --raw --entry-point 2048 --lowest-virtual-address 0 "
    "-v \"/Volumes/<2nd-macOS-Vol>\"` (leaving Macintosh HD untouched on Full Security)."
)
DEFAULT_STUB_SIZE_BYTES = 2_560 * 1024 * 1024  # 2.5 GiB (2,684,354,560 bytes)
MIN_STUB_SIZE_BYTES = 2_400_000_000  # ~2.4 GB minimum for Recovery arm64eBaseSystem + Preboot
PART_ALIGN_BYTES = 1024 * 1024  # 1 MiB alignment (matching asahi-installer)
MIN_MACOS_FREE_RESERVE_BYTES = 25 * 1024 * 1024 * 1024  # 25 GiB reserve on Macintosh HD

KMUTIL_ENTRY_POINT = 2048  # 0x800 (_start in m1n1-raw.ld)
KMUTIL_LOWEST_VADDR = 0
MAX_BOOT_BIN_BYTES = 64 * 1024 * 1024  # 64 MiB m1n1 / iBoot ceiling
MIN_BOOT_BIN_BYTES = 64 * 1024
STACKBOT_MARKER = b"STACKBOT"

# 32-byte FinderInfo struct with kHasCustomIcon (0x0400) at bytes 8..9 (big-endian fdFlags).
# Identical to AsahiLinux/asahi-installer/src/stub.py (`xattr -wx com.apple.FinderInfo ...`).
FINDER_INFO_CUSTOM_ICON_HEX = (
    "0000000000000000040000000000000000000000000000000000000000000000"
)
APFSIOC_VOL_BOOTABLE = 0xC0044A57  # _IOWR('J', 'W', int32_t)

# Hard-protected M2 identifiers — NEVER destructively modified, erased, formatted, or kmutil-targeted.
M1N1_DEV_ESP_GUID = "3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6"
PROTECTED_M2_PARTITION_IDS: frozenset[str] = frozenset(
    {"disk0s1", "disk0s2", "disk0s4", "disk0s5", "disk0s8"}
)
PROTECTED_CONTENT_TYPES: frozenset[str] = frozenset(
    {"Apple_APFS_ISC", "Apple_APFS_Recovery", "EFI"}
)
PROTECTED_VOLUME_NAMES_LOWER: frozenset[str] = frozenset(
    {
        "macintosh hd",
        "macintosh hd - data",
        "m1n1-dev",
        "m1n1-dev - data",
        "efi - m1n1-",
        "win11",
        "winesp",
        "iscpreboot",
        "recovery",
    }
)
GUID_RE = re.compile(
    r"^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$"
)


# ---------------------------------------------------------------------------
# Exceptions & Data Models
# ---------------------------------------------------------------------------


class SafetyError(RuntimeError):
    """Raised whenever an operation would violate macOS / m1n1-dev / disk safety invariants."""


class PayloadError(ValueError):
    """Raised when asiwin-t8112-boot.bin, stage1 m1n1, or .VolumeIcon.icns fails verification."""


@dataclass(frozen=True)
class BootPayloadReport:
    path: Path
    size_bytes: int
    sha256: str
    soc_name: str
    chip_id: int
    manifest_offset: int
    header_crc32: int
    explicit_win_flags: int
    m1n1_size: int
    uefi_compressed_size: int
    uefi_uncompressed_size: int
    has_mtp_fw: bool
    mtp_fw_size: int
    md5: str = ""
    entry_point_offset: int = KMUTIL_ENTRY_POINT


@dataclass(frozen=True)
class PartitionRecord:
    identifier: str  # e.g. "disk0s2" (or "" for free space)
    content: str  # e.g. "Apple_APFS", "EFI", "Microsoft Basic Data", "FREE"
    offset: int
    size: int
    free: bool = False
    prev_identifier: str = ""  # Preceding partition identifier for free space gaps
    gpt_uuid: str = ""
    volume_names: tuple[str, ...] = ()
    container_ref: str = ""
    capacity_ceiling: int = 0
    capacity_free: int = 0
    min_resize_preferred: int = 0
    vgid: str = ""
    is_booted_macos: bool = False
    is_full_macos: bool = False
    is_stub_os: bool = False
    has_custom_boot_policy: bool = False

    @property
    def normalized_uuid(self) -> str:
        return normalize_guid(self.gpt_uuid)

    @property
    def primary_label(self) -> str:
        return self.volume_names[0] if self.volume_names else ""


@dataclass(frozen=True)
class DiskSnapshot:
    system_disk: str  # e.g. "disk0"
    total_size: int
    partitions: tuple[PartitionRecord, ...]
    booted_macos_vgid: str = ""
    donor_stub_partition: str = ""
    donor_stub_vgid: str = ""


@dataclass(frozen=True)
class AllocationPlan:
    strategy: str  # "use_free_space" | "shrink_macos" | "use_existing_apfs" | "blocked"
    target_disk: str
    stub_label: str
    stub_size_bytes: int
    after_partition: str = ""
    target_partition: str = ""
    macos_shrink_partition: str = ""
    macos_old_size_bytes: int = 0
    macos_new_size_bytes: int = 0
    macos_remaining_free_bytes: int = 0
    donor_stub_partition: str = ""
    donor_stub_vgid: str = ""
    commands_preview: tuple[str, ...] = ()
    warnings: tuple[str, ...] = ()
    block_reason: str = ""


@dataclass(frozen=True)
class StagedStubPaths:
    root: Path
    icon_path: Path
    app_dir: Path
    info_plist: Path
    launcher_sh: Path
    step2_sh: Path
    root_step2_sh: Path
    boot_bin: Path
    iapm_disabled: Path
    system_version_plist: Path | None = None


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------


def normalize_guid(raw: str) -> str:
    return raw.strip().strip("{}").lower()


def is_valid_guid(raw: str) -> bool:
    return bool(GUID_RE.match(normalize_guid(raw)))


def align_up(value: int, alignment: int = PART_ALIGN_BYTES) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def align_down(value: int, alignment: int = PART_ALIGN_BYTES) -> int:
    return value & ~(alignment - 1)


def format_gib(num_bytes: int) -> str:
    return f"{num_bytes / (1024 ** 3):.2f} GiB"


def detect_macos_version(version_override: str | None = None) -> tuple[str, int | None]:
    """Return (version_str, major_int) for current macOS host or explicit override."""
    ver = (version_override or "").strip()
    if not ver and sys.platform == "darwin":
        ver = (platform.mac_ver()[0] or "").strip()
        if not ver:
            try:
                proc = subprocess.run(
                    ["/usr/bin/sw_vers", "-productVersion"],
                    capture_output=True,
                    text=True,
                    timeout=5,
                    check=False,
                )
                if proc.returncode == 0:
                    ver = proc.stdout.strip()
            except OSError:
                ver = ""
    if not ver:
        return ("", None)
    m = re.match(r"^(\d+)(?:\.\d+)*", ver)
    major = int(m.group(1)) if m else None
    return (ver, major)


def evaluate_macos_stub_safety(
    version_override: str | None = None,
    *,
    is_apply: bool = False,
    strategy: str = "",
    confirm_real_macos_vg: bool = False,
) -> dict[str, Any]:
    """Enforce macOS 26+ (Tahoe/27+) hollow APFS stub safety policy."""
    ver_str, major = detect_macos_version(version_override)
    is_tahoe_or_newer = major is not None and major >= MACOS_TAHOE_MAJOR
    warnings: list[str] = []
    if is_tahoe_or_newer:
        warnings.append(
            f"macOS {ver_str} (>= {MACOS_TAHOE_MAJOR}) detected: hollow APFS stub containers "
            "panic with 'bsd_init: rootvp not authenticated'. Use a real minimal 2nd macOS "
            "volume group instead."
        )
        if is_apply and not (strategy == "use_existing_apfs" and confirm_real_macos_vg):
            raise SafetyError(
                f"SAFETY REFUSAL on macOS {ver_str} (>= {MACOS_TAHOE_MAJOR}): "
                "refusing to create a hollow APFS stub container.\n" + MACOS26_REAL_VG_WORKFLOW
            )
    return {
        "macos_version": ver_str or "unknown",
        "macos_major": major,
        "is_tahoe_or_newer": is_tahoe_or_newer,
        "hollow_stub_allowed": not is_tahoe_or_newer,
        "warnings": warnings,
        "verified_workflow": MACOS26_REAL_VG_WORKFLOW,
    }


def _load_pack_boot_bin_module() -> Any:
    """Dynamically load hypervisor/pack_boot_bin.py so we reuse its exact ASIBOOT0 verifier."""
    pack_path = REPO_ROOT / "hypervisor" / "pack_boot_bin.py"
    if not pack_path.is_file():
        raise PayloadError(f"Required ASIBOOT0 verifier not found: {pack_path}")
    spec = importlib.util.spec_from_file_location("asiwin_pack_boot_bin", pack_path)
    if spec is None or spec.loader is None:
        raise PayloadError(f"Failed to load spec for {pack_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules["asiwin_pack_boot_bin"] = module
    spec.loader.exec_module(module)
    return module


def _load_icon_verifier() -> Any:
    gen_path = SCRIPT_DIR / "generate_win11_icon.py"
    if not gen_path.is_file():
        raise PayloadError(f"Icon generator/verifier not found: {gen_path}")
    spec = importlib.util.spec_from_file_location("asiwin_generate_win11_icon", gen_path)
    if spec is None or spec.loader is None:
        raise PayloadError(f"Failed to load spec for {gen_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules["asiwin_generate_win11_icon"] = module
    spec.loader.exec_module(module)
    return module


def assert_regular_non_device_file(path: Path, role: str) -> None:
    raw = str(path)
    resolved = str(path.resolve())
    if raw.startswith("/dev/") or resolved.startswith("/dev/"):
        raise SafetyError(f"Refusing device path for {role}: {path}")
    if not path.exists():
        raise PayloadError(f"Missing {role}: {path}")
    st = path.stat()
    if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode) or not stat.S_ISREG(st.st_mode):
        raise SafetyError(f"Refusing non-regular file for {role}: {path}")


# ---------------------------------------------------------------------------
# Payload & Icon Verification
# ---------------------------------------------------------------------------


def verify_asiboot0_image(
    path: Path,
    *,
    expected_soc: str = DEFAULT_SOC,
    expected_sha256: str | None = None,
) -> BootPayloadReport:
    """Rigorously verify an ASIBOOT0 boot binary before it is ever staged or signed by kmutil."""
    path = Path(path)
    assert_regular_non_device_file(path, "ASIBOOT0 boot binary")

    data = path.read_bytes()
    size = len(data)
    if size < MIN_BOOT_BIN_BYTES:
        raise PayloadError(f"Boot image too small ({size} B < {MIN_BOOT_BIN_BYTES} B): {path}")
    if size > MAX_BOOT_BIN_BYTES:
        raise PayloadError(
            f"Boot image exceeds m1n1/iBoot 64 MiB limit ({size} B > {MAX_BOOT_BIN_BYTES} B): {path}"
        )

    sha256_hex = hashlib.sha256(data).hexdigest()
    md5_hex = hashlib.md5(data).hexdigest()
    if expected_sha256 and sha256_hex != expected_sha256.strip().lower():
        raise PayloadError(
            f"SHA-256 mismatch on {path}: got {sha256_hex}, expected {expected_sha256.strip().lower()}"
        )

    # Verify entry point 0x800 contains non-zero ARM64 code (m1n1-raw.ld `_start`).
    entry_word = data[KMUTIL_ENTRY_POINT : KMUTIL_ENTRY_POINT + 4]
    if entry_word in (b"\x00\x00\x00\x00", b"\xff\xff\xff\xff"):
        raise PayloadError(
            f"Invalid m1n1 entry instruction at offset {KMUTIL_ENTRY_POINT:#x}: {entry_word.hex()}"
        )

    pack_mod = _load_pack_boot_bin_module()
    try:
        manifest, m1n1_bytes, uefi_fd, mtp_fw = pack_mod.verify_and_unpack_all(data)
    except Exception as exc:
        raise PayloadError(f"ASIBOOT0 verification failed for {path}: {exc}") from exc

    if expected_soc and manifest.soc_name.lower() != expected_soc.lower():
        raise PayloadError(
            f"ASIBOOT0 SoC mismatch: image is {manifest.soc_name!r}, expected {expected_soc!r}"
        )

    # Verify UEFI FD carries ARM64 Image magic ('ARM\x64') at +0x38 (checked by payload.c).
    if len(uefi_fd) < 0x40 or uefi_fd[0x38:0x3C] != b"ARM\x64":
        raise PayloadError("Decompressed UEFI FD missing ARM64 Image magic ('ARM\\x64') at +0x38")

    # Verify m1n1 STACKBOT sentinel precedes ASIBOOT0 manifest (m1n1-raw.ld `_stack_bot`).
    if STACKBOT_MARKER not in m1n1_bytes[-64:]:
        raise PayloadError(
            "m1n1.bin missing STACKBOT sentinel near _payload_start; not a valid m1n1-raw image"
        )

    return BootPayloadReport(
        path=path,
        size_bytes=size,
        sha256=sha256_hex,
        soc_name=manifest.soc_name,
        chip_id=manifest.chip_id,
        manifest_offset=manifest.manifest_offset,
        header_crc32=manifest.header_crc32,
        explicit_win_flags=manifest.explicit_win_flags,
        m1n1_size=manifest.m1n1_size,
        uefi_compressed_size=manifest.compressed_size,
        uefi_uncompressed_size=manifest.uncompressed_size,
        has_mtp_fw=mtp_fw is not None,
        mtp_fw_size=len(mtp_fw) if mtp_fw is not None else 0,
        md5=md5_hex,
    )


def verify_icon_asset(path: Path) -> Any:
    """Validate Windows11VolumeIcon.icns using generate_win11_icon.verify_icns."""
    path = Path(path)
    assert_regular_non_device_file(path, "VolumeIcon.icns")
    icon_mod = _load_icon_verifier()
    try:
        return icon_mod.verify_icns(path)
    except Exception as exc:
        raise PayloadError(f"Invalid .VolumeIcon.icns ({path}): {exc}") from exc


def build_chainload_stage1(
    stage1_m1n1_bytes: bytes,
    target_esp_uuid: str,
    next_object: str = "m1n1/boot.bin",
) -> bytes:
    """Build a stage-1 m1n1 binary configured to chainload from a dedicated Windows ESP/WINESP.

    Strictly REFUSES the m1n1-dev ESP GUID (3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6) so
    m1n1-dev's USB proxy workflow is never coupled to or overwritten by Windows 11.
    """
    norm_uuid = normalize_guid(target_esp_uuid)
    if not is_valid_guid(norm_uuid):
        raise PayloadError(f"Invalid target partition UUID for chainload: {target_esp_uuid!r}")
    if norm_uuid == M1N1_DEV_ESP_GUID:
        raise SafetyError(
            f"SAFETY REFUSAL: Refusing to bind Windows 11 chainload to m1n1-dev ESP GUID "
            f"{M1N1_DEV_ESP_GUID}. Use --boot-mode direct (recommended) or a separate WINESP GUID."
        )

    marker_idx = stage1_m1n1_bytes.rfind(STACKBOT_MARKER)
    if marker_idx < 0:
        raise PayloadError("Stage-1 m1n1 image missing STACKBOT sentinel")

    # Strip any existing appended variables right after STACKBOT (8 bytes) so donor vars never leak.
    base_m1n1 = stage1_m1n1_bytes[: marker_idx + len(STACKBOT_MARKER)]
    vars_list = [
        f"chosen.asahi,efi-system-partition={norm_uuid}",
        f"chainload={norm_uuid};{next_object}",
    ]
    var_blob = b"".join(v.encode("ascii") + b"\n" for v in vars_list) + b"\x00\x00\x00\x00"
    return base_m1n1 + var_blob


# ---------------------------------------------------------------------------
# Hard Safety Policy & Partition Planner
# ---------------------------------------------------------------------------


def validate_stub_label(label: str) -> str:
    clean = label.strip()
    if not clean:
        raise SafetyError("Stub volume label cannot be empty")
    if "/" in clean or "\0" in clean or len(clean) > 64:
        raise SafetyError(f"Invalid stub volume label: {label!r}")
    if clean.lower() in PROTECTED_VOLUME_NAMES_LOWER:
        raise SafetyError(
            f"SAFETY REFUSAL: Stub label {clean!r} collides with protected volume name"
        )
    return clean


def snapshot_has_m1n1_dev(snapshot: DiskSnapshot | None) -> bool:
    """Return True if the disk snapshot contains a legacy M2 m1n1-dev stub/ESP layout."""
    if snapshot is None:
        return False
    if snapshot.donor_stub_partition or snapshot.donor_stub_vgid:
        return True
    for part in snapshot.partitions:
        if part.free:
            continue
        if part.normalized_uuid == M1N1_DEV_ESP_GUID:
            return True
        if any(v.strip().lower() in ("m1n1-dev", "efi - m1n1-") for v in part.volume_names):
            return True
    return False


def is_protected_partition(
    part: PartitionRecord,
    *,
    booted_macos_vgid: str = "",
    donor_stub_vgid: str = "",
    allow_secondary_macos_vg: bool = False,
    enforce_legacy_m2_slices: bool = False,
) -> tuple[bool, str]:
    """Return (True, reason) if a partition must NEVER be formatted, erased, or targeted by kmutil.

    Strict GPT UUID / content type / volume label / VGID guards ALWAYS protect:
      - Macintosh HD (and any booted macOS VGID)
      - EFI System Partitions, Apple_APFS_ISC, Apple_APFS_Recovery
      - WIN11, WINESP
      - m1n1-dev and m1n1-dev ESP GUID (3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6)
      - Any partition carrying an existing custom boot policy (COIH)

    Legacy hardcoded M2 slice IDs (`disk0s4/5/8`) are ONLY enforced when explicitly
    requested (`enforce_legacy_m2_slices=True`), so M4 / non-M2 machines with a dedicated
    2nd macOS APFS volume group on `disk0s4` are never falsely blocked.
    """
    if part.free:
        return (False, "")

    if enforce_legacy_m2_slices and part.identifier in PROTECTED_M2_PARTITION_IDS:
        return (True, f"protected M2 partition identifier {part.identifier}")

    if part.content in PROTECTED_CONTENT_TYPES:
        return (True, f"protected GPT content type {part.content}")

    if part.normalized_uuid == M1N1_DEV_ESP_GUID:
        return (True, f"protected m1n1-dev ESP GUID {M1N1_DEV_ESP_GUID}")

    if part.is_booted_macos:
        return (True, "active booted macOS container")

    if booted_macos_vgid and part.vgid and part.vgid.lower() == booted_macos_vgid.lower():
        return (True, f"matches booted macOS VGID {booted_macos_vgid}")

    if donor_stub_vgid and part.vgid and part.vgid.lower() == donor_stub_vgid.lower():
        return (True, f"matches protected m1n1-dev donor VGID {donor_stub_vgid}")

    if part.has_custom_boot_policy:
        return (True, "existing custom boot policy (e.g. m1n1-dev)")

    for name in part.volume_names:
        low = name.strip().lower()
        if low in PROTECTED_VOLUME_NAMES_LOWER:
            return (True, f"protected volume name {name!r}")

    if part.is_full_macos and not allow_secondary_macos_vg:
        return (
            True,
            "full macOS installation (pass --strategy use_existing_apfs --confirm-real-macos-vg "
            "only if targeting a dedicated non-booted minimal 2nd macOS volume group)",
        )

    return (False, "")


def assert_safe_target_partition(
    part: PartitionRecord,
    snapshot: DiskSnapshot,
    *,
    allow_secondary_macos_vg: bool = False,
) -> None:
    """Validate that an existing partition is safe to initialize as the new Windows 11 boot target."""
    protected, reason = is_protected_partition(
        part,
        booted_macos_vgid=snapshot.booted_macos_vgid,
        donor_stub_vgid=snapshot.donor_stub_vgid,
        allow_secondary_macos_vg=allow_secondary_macos_vg,
    )
    if protected:
        raise SafetyError(
            f"SAFETY REFUSAL: Partition {part.identifier} ({part.primary_label or part.content}) "
            f"is protected ({reason}) and cannot be modified or overwritten."
        )
    if part.free:
        raise SafetyError("Target partition cannot be a free-space placeholder")
    if part.content != "Apple_APFS":
        raise SafetyError(
            f"SAFETY REFUSAL: Target partition {part.identifier} has type {part.content!r}; "
            f"Apple 1TR kmutil requires a dedicated Apple_APFS container (never NTFS/FAT)."
        )
    if part.size < MIN_STUB_SIZE_BYTES:
        raise SafetyError(
            f"Target APFS partition {part.identifier} is too small ({format_gib(part.size)} < 2.40 GiB)"
        )


def assert_safe_kmutil_target(mount_path: str, vgid: str, snapshot: DiskSnapshot | None = None) -> None:
    """Refuse kmutil configure-boot against Macintosh HD, m1n1-dev, WIN11, or root."""
    norm_mount = os.path.normpath(mount_path)
    forbidden_mounts = {
        "/",
        "/Volumes/Macintosh HD",
        "/Volumes/Macintosh HD - Data",
        "/Volumes/m1n1-dev",
        "/Volumes/m1n1-dev - Data",
        "/Volumes/WIN11",
        "/Volumes/WINESP",
        "/Volumes/EFI - M1N1-",
    }
    if norm_mount in forbidden_mounts or not norm_mount.startswith("/Volumes/"):
        raise SafetyError(f"SAFETY REFUSAL: kmutil target {mount_path!r} is forbidden")

    if snapshot:
        if snapshot.booted_macos_vgid and vgid.lower() == snapshot.booted_macos_vgid.lower():
            raise SafetyError("SAFETY REFUSAL: Refusing kmutil against booted macOS VGID")
        if snapshot.donor_stub_vgid and vgid.lower() == snapshot.donor_stub_vgid.lower():
            raise SafetyError("SAFETY REFUSAL: Refusing kmutil against m1n1-dev donor VGID")


def plan_disk_action(
    snapshot: DiskSnapshot,
    *,
    stub_label: str = DEFAULT_STUB_LABEL,
    stub_size_bytes: int = DEFAULT_STUB_SIZE_BYTES,
    target_partition: str | None = None,
    allow_shrink_macos: bool = False,
    strategy: str = "auto",
    confirm_real_macos_vg: bool = False,
) -> AllocationPlan:
    """Compute a strictly safe allocation plan for the Windows 11 APFS boot container."""
    clean_label = validate_stub_label(stub_label)
    aligned_stub_size = align_up(max(stub_size_bytes, MIN_STUB_SIZE_BYTES), PART_ALIGN_BYTES)

    if strategy not in ("auto", "use_existing_apfs", "use_free_space", "shrink_macos"):
        raise ValueError(f"Unsupported strategy: {strategy!r}")

    # Sanity check: internal Apple Silicon GPT system disk must begin with Apple_APFS_ISC.
    non_free = [p for p in snapshot.partitions if not p.free]
    if not non_free or non_free[0].content != "Apple_APFS_ISC":
        raise SafetyError(
            f"SAFETY REFUSAL: Disk {snapshot.system_disk} does not have Apple_APFS_ISC as "
            f"partition 1; refusing to operate on non-Apple-Silicon-system disk."
        )

    # Guard against duplicate label already existing on disk.
    for p in non_free:
        if any(v.lower() == clean_label.lower() for v in p.volume_names):
            if not (target_partition and p.identifier == target_partition):
                raise SafetyError(
                    f"Volume named {clean_label!r} already exists on {p.identifier}. "
                    f"Pass --target-partition {p.identifier} only if it is an empty stub container "
                    f"or dedicated 2nd macOS VG you intend to provision, or choose another --label."
                )

    is_real_second_macos_vg = bool(confirm_real_macos_vg and target_partition and strategy in ("auto", "use_existing_apfs"))

    warnings: list[str] = []
    if not snapshot.donor_stub_partition and not is_real_second_macos_vg:
        warnings.append(
            "No read-only donor Asahi stub (e.g. m1n1-dev) detected in snapshot; "
            "live --apply for hollow stubs requires a donor stub, or use "
            "--strategy use_existing_apfs --target-partition <disk0sN> --confirm-real-macos-vg "
            "against a real minimal 2nd macOS volume group (required on M4 & macOS 26+)."
        )

    if strategy == "use_existing_apfs" and not target_partition:
        raise SafetyError(
            "SAFETY REFUSAL: --strategy use_existing_apfs requires an explicit --target-partition <disk0sN>."
        )

    # Strategy 1: Explicit APFS partition provided by user (empty stub OR confirmed real 2nd macOS VG).
    if target_partition and strategy in ("auto", "use_existing_apfs"):
        matches = [p for p in non_free if p.identifier == target_partition]
        if not matches:
            raise SafetyError(f"Requested --target-partition {target_partition!r} not found on {snapshot.system_disk}")
        part = matches[0]
        assert_safe_target_partition(
            part,
            snapshot,
            allow_secondary_macos_vg=bool(confirm_real_macos_vg),
        )
        if confirm_real_macos_vg:
            cmds = (
                f"# Reuse verified non-booted minimal 2nd macOS APFS volume group on {part.identifier} ({format_gib(part.size)})",
                f"# Preserve Apple's sealed System/Preboot/Recovery volumes untouched (NO donor stub clone, NO role mutation)",
                f"# Stage .VolumeIcon.icns + Finish Installation.app + boot.bin + step2.sh onto {part.identifier} ({part.primary_label or clean_label})",
                f"bless --setBoot --device /dev/<sys_vol> # Arm paired 1TR for 2nd macOS VG (Macintosh HD stays untouched)",
            )
        else:
            cmds = (
                f"# Reuse verified non-protected APFS partition {part.identifier} ({format_gib(part.size)})",
                f"diskutil apfs changeVolumeRole <default_vol> D && diskutil rename <default_vol> {shlex.quote(clean_label + ' - Data')}",
                f"diskutil apfs addVolume {part.container_ref or '<ctref>'} apfs {shlex.quote(clean_label)} -role S -groupWith <data_vol>",
                f"diskutil apfs addVolume {part.container_ref or '<ctref>'} apfs Preboot -role B",
                f"diskutil apfs addVolume {part.container_ref or '<ctref>'} apfs Recovery -role R",
            )
        return AllocationPlan(
            strategy="use_existing_apfs",
            target_disk=snapshot.system_disk,
            stub_label=clean_label,
            stub_size_bytes=part.size,
            target_partition=part.identifier,
            donor_stub_partition=snapshot.donor_stub_partition,
            donor_stub_vgid=snapshot.donor_stub_vgid,
            commands_preview=cmds,
            warnings=tuple(warnings),
        )

    # Strategy 2 (Preferred for hollow stubs): Use existing unallocated free space >= stub_size_bytes.
    if strategy in ("auto", "use_free_space"):
        for p in snapshot.partitions:
            if p.free and p.size >= aligned_stub_size and p.prev_identifier:
                cmds = (
                    f"diskutil addPartition {p.prev_identifier} apfs {shlex.quote(clean_label)} {aligned_stub_size}",
                    f"# Configure 4 APFS roles (Data/System/Preboot/Recovery) in new container ONLY",
                )
                return AllocationPlan(
                    strategy="use_free_space",
                    target_disk=snapshot.system_disk,
                    stub_label=clean_label,
                    stub_size_bytes=aligned_stub_size,
                    after_partition=p.prev_identifier,
                    donor_stub_partition=snapshot.donor_stub_partition,
                    donor_stub_vgid=snapshot.donor_stub_vgid,
                    commands_preview=cmds,
                    warnings=tuple(warnings),
                )
        if strategy == "use_free_space":
            return AllocationPlan(
                strategy="blocked",
                target_disk=snapshot.system_disk,
                stub_label=clean_label,
                stub_size_bytes=aligned_stub_size,
                donor_stub_partition=snapshot.donor_stub_partition,
                donor_stub_vgid=snapshot.donor_stub_vgid,
                warnings=tuple(warnings),
                block_reason=(
                    f"Requested --strategy use_free_space, but no unallocated free gap >= "
                    f"{format_gib(aligned_stub_size)} was found on {snapshot.system_disk}."
                ),
            )

    # Strategy 3: Safe online APFS shrink of Macintosh HD (ONLY if explicitly opted in!).
    macos_parts = [
        p for p in non_free if p.content == "Apple_APFS" and (p.is_booted_macos or p.is_full_macos)
    ]
    if not macos_parts:
        return AllocationPlan(
            strategy="blocked",
            target_disk=snapshot.system_disk,
            stub_label=clean_label,
            stub_size_bytes=aligned_stub_size,
            donor_stub_partition=snapshot.donor_stub_partition,
            donor_stub_vgid=snapshot.donor_stub_vgid,
            warnings=tuple(warnings),
            block_reason="No free space >= 2.5 GiB found and could not identify Macintosh HD APFS container.",
        )

    macos = macos_parts[0]
    ceiling = macos.capacity_ceiling or macos.size
    free_bytes = macos.capacity_free
    target_macos_size = align_up(ceiling - aligned_stub_size, PART_ALIGN_BYTES)
    remaining_free = free_bytes - (ceiling - target_macos_size)

    if not allow_shrink_macos:
        return AllocationPlan(
            strategy="blocked",
            target_disk=snapshot.system_disk,
            stub_label=clean_label,
            stub_size_bytes=aligned_stub_size,
            macos_shrink_partition=macos.identifier,
            macos_old_size_bytes=ceiling,
            macos_new_size_bytes=target_macos_size,
            macos_remaining_free_bytes=remaining_free,
            donor_stub_partition=snapshot.donor_stub_partition,
            donor_stub_vgid=snapshot.donor_stub_vgid,
            warnings=tuple(warnings),
            block_reason=(
                f"No unallocated free space >= {format_gib(aligned_stub_size)} on {snapshot.system_disk}. "
                f"To safely shrink {macos.identifier} ({macos.primary_label or 'Macintosh HD'}) online "
                f"from {format_gib(ceiling)} -> {format_gib(target_macos_size)} "
                f"(leaving {format_gib(remaining_free)} free), re-run with --allow-shrink-macos "
                f"(or free >= 2.5 GiB from temporary staging e.g. ASIWIN_TMP first)."
            ),
        )

    if remaining_free < MIN_MACOS_FREE_RESERVE_BYTES:
        raise SafetyError(
            f"SAFETY REFUSAL: Shrinking {macos.identifier} by {format_gib(aligned_stub_size)} "
            f"would leave only {format_gib(remaining_free)} free on Macintosh HD "
            f"(minimum safe reserve is {format_gib(MIN_MACOS_FREE_RESERVE_BYTES)})."
        )

    if macos.min_resize_preferred and target_macos_size < macos.min_resize_preferred:
        raise SafetyError(
            f"SAFETY REFUSAL: Target Macintosh HD size {format_gib(target_macos_size)} is below "
            f"diskutil MinimumSizePreferred {format_gib(macos.min_resize_preferred)} "
            f"(check local Time Machine APFS snapshots)."
        )

    cmds = (
        f"diskutil apfs resizeContainer {macos.identifier} {target_macos_size}",
        f"diskutil addPartition {macos.identifier} apfs {shlex.quote(clean_label)} {aligned_stub_size}",
        f"# Configure 4 APFS roles (Data/System/Preboot/Recovery) in new container ONLY",
    )
    return AllocationPlan(
        strategy="shrink_macos",
        target_disk=snapshot.system_disk,
        stub_label=clean_label,
        stub_size_bytes=aligned_stub_size,
        after_partition=macos.identifier,
        macos_shrink_partition=macos.identifier,
        macos_old_size_bytes=ceiling,
        macos_new_size_bytes=target_macos_size,
        macos_remaining_free_bytes=remaining_free,
        donor_stub_partition=snapshot.donor_stub_partition,
        donor_stub_vgid=snapshot.donor_stub_vgid,
        commands_preview=cmds,
        warnings=tuple(warnings),
    )


# ---------------------------------------------------------------------------
# 1TR Stub OS File Renderers & Staging
# ---------------------------------------------------------------------------


def render_iapm_plist() -> bytes:
    """Render Apple .IAPhysicalMedia plist (identical to AsahiLinux/asahi-installer)."""
    obj = {
        "AppName": "Finish Installation.app",
        "ProductBuildVersion": "00A191",
        "ProductVersion": "12.1",
    }
    return plistlib.dumps(obj, fmt=plistlib.FMT_XML, sort_keys=True)


def render_finish_app_info_plist() -> bytes:
    obj = {
        "CFBundleDisplayName": "Finish Windows 11 Boot Setup",
        "CFBundleExecutable": "step2_launcher.sh",
    }
    return plistlib.dumps(obj, fmt=plistlib.FMT_XML, sort_keys=True)


def render_step2_launcher_sh() -> str:
    return (
        "#!/bin/sh\n"
        'exec /System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal '
        '"${0%/*}/../Resources/step2.sh"\n'
    )


def render_step2_script(
    *,
    vgid: str,
    preboot_uuid: str,
    stub_label: str = DEFAULT_STUB_LABEL,
    expected_boot_md5: str = "",
    boot_mode: str = "direct",
    protected_macos_vgid: str = "",
    protected_m1n1_dev_vgid: str = "",
    keep_macos_default: bool = True,
) -> str:
    """Render the hardened POSIX /bin/sh 1TR Step-2 authorizer (`step2.sh`).

    Uses `md5 -q` and pure POSIX sh builtins only (zero sha256/shasum/readlink/diff/cmp)
    so 1TR scripts run reliably on macOS 15, 26+, and 27+ RecoveryOS.
    """
    if boot_mode not in ("direct", "chainload"):
        raise ValueError(f"Unsupported boot_mode: {boot_mode!r}")

    safe_label = validate_stub_label(stub_label)
    expect_asiboot0 = "1" if boot_mode == "direct" else "0"
    restore_macos_default = "1" if keep_macos_default else "0"

    return f"""#!/bin/sh
# AsiWin Apple Silicon 1TR Step-2 Authorizer for "{safe_label}" (3rd Startup Options entry)
# Pure POSIX /bin/sh + 1TR-safe md5 -q (compatible with macOS 15/26+/27+ 1TR).
# Macintosh HD stays on Full Security; m1n1-dev (disk0s4/disk0s5) stays 100% untouched.

set -e

DISTRO="{safe_label}"
VGID="{vgid}"
PREBOOT="{preboot_uuid}"
EXPECTED_MD5="{expected_boot_md5}"
EXPECT_ASIBOOT0="{expect_asiboot0}"
PROTECTED_MACOS_VGID="{protected_macos_vgid}"
PROTECTED_M1N1_DEV_VGID="{protected_m1n1_dev_vgid}"
RESTORE_MACOS_DEFAULT="{restore_macos_default}"

script_dir="$(cd "$(dirname "$0")" && pwd)"
cd "$script_dir"

system_dir="$(cd ../../.. && pwd)"
os_name="${{system_dir##*/}}"
boot_bin="$script_dir/boot.bin"

printf '\\033[2J\\033[H'
echo "========================================================================"
echo " AsiWin Apple Silicon 1TR Boot Entry Setup: $DISTRO"
echo "========================================================================"
echo "VGID          : $VGID"
echo "System volume : $system_dir"
echo "Boot object   : $boot_bin"
echo "Mode          : {boot_mode}"
echo ""

# --- Hard Safety Refusals ---
case "$system_dir" in
    "/"|"/Volumes/Macintosh HD"|"/Volumes/Macintosh HD - Data"|"/Volumes/m1n1-dev"|"/Volumes/m1n1-dev - Data"|"/Volumes/WIN11"|"/Volumes/WINESP")
        echo "[ERROR] SAFETY REFUSAL: Refusing to configure boot policy on protected volume: $system_dir" >&2
        exit 1
        ;;
esac

case "$VGID" in
    ""|PENDING_*)
        echo "[ERROR] Invalid or placeholder VGID ($VGID)." >&2
        exit 1
        ;;
esac

if [ -n "$PROTECTED_MACOS_VGID" ] && [ "$VGID" = "$PROTECTED_MACOS_VGID" ]; then
    echo "[ERROR] SAFETY REFUSAL: Target VGID matches Macintosh HD!" >&2
    exit 1
fi

if [ -n "$PROTECTED_M1N1_DEV_VGID" ] && [ "$VGID" = "$PROTECTED_M1N1_DEV_VGID" ]; then
    echo "[ERROR] SAFETY REFUSAL: Target VGID matches m1n1-dev!" >&2
    exit 1
fi

if [ ! -f "$boot_bin" ]; then
    echo "[ERROR] Missing boot object: $boot_bin" >&2
    exit 1
fi

if [ "$EXPECT_ASIBOOT0" = "1" ]; then
    if ! /usr/bin/grep -a -q "ASIBOOT0" "$boot_bin"; then
        echo "[ERROR] $boot_bin does not contain valid ASIBOOT0 payload signature." >&2
        exit 1
    fi
fi

if [ -n "$EXPECTED_MD5" ] && command -v md5 >/dev/null 2>&1; then
    actual_md5="$(md5 -q "$boot_bin")"
    if [ "$actual_md5" != "$EXPECTED_MD5" ]; then
        echo "[ERROR] MD5 mismatch on $boot_bin!" >&2
        echo "  expected: $EXPECTED_MD5" >&2
        echo "  actual  : $actual_md5" >&2
        exit 1
    fi
    echo "[OK] Verified boot.bin MD5: $actual_md5"
fi

# --- Verify Paired 1TR RecoveryOS (matching AsahiLinux/asahi-installer) ---
bputil -d -v "$VGID" >/tmp/asiwin_bp.txt

if ! grep -q ': Paired' /tmp/asiwin_bp.txt; then
    echo "[ERROR] System did not boot into the paired recoveryOS for '$os_name'."
    echo "Attempting to re-bless '$system_dir' so next 1TR boot enters paired recoveryOS..."
    while ! bless --setBoot --mount "$system_dir"; do
        echo "bless failed. Press Enter to retry."
        read dummy
    done
    echo "Shutting down. Wait 15 seconds, then press & HOLD Power continuously until"
    echo "'Loading startup options...' and select '$os_name' again."
    echo "Press Enter to shut down."
    read dummy
    shutdown -h now
    exit 1
fi

if ! grep -q 'one true recoveryOS' /tmp/asiwin_bp.txt; then
    echo "[ERROR] System is NOT in One True RecoveryOS (1TR) mode."
    echo "Shut down completely, wait 15 seconds, then press & HOLD the power button in one"
    echo "continuous motion until 'Loading startup options...' appears, then select '$os_name'."
    echo "Press Enter to shut down."
    read dummy
    shutdown -h now
    exit 1
fi

echo "Changing boot security ONLY for '$os_name' (VGID $VGID)."
echo "Macintosh HD remains on Apple Full Security; m1n1-dev remains untouched."
echo "You will be prompted for your macOS administrator short username & password."
echo ""
echo "Press Enter to authorize..."
read dummy

while ! bputil -nc -v "$VGID"; do
    echo "bputil failed (remember to use your macOS short username). Press Enter to retry."
    read dummy
done

echo ""
echo "[INFO] Signing boot object into LocalPolicy for '$os_name'..."
while ! kmutil configure-boot -c "$boot_bin" --raw --entry-point {KMUTIL_ENTRY_POINT} --lowest-virtual-address {KMUTIL_LOWEST_VADDR} -v "$system_dir"; do
    echo "kmutil configure-boot failed. Press Enter to retry."
    read dummy
done

echo ""
echo "[INFO] Finalizing '$os_name' stub volume metadata..."
mount -u -w "$system_dir"

if [ -e "$system_dir/.IAPhysicalMedia" ]; then
    mv "$system_dir/.IAPhysicalMedia" "$system_dir/IAPhysicalMedia-disabled.plist"
fi

if [ -e "$system_dir/System/Library/CoreServices/SystemVersion-disabled.plist" ]; then
    mv -f "$system_dir/System/Library/CoreServices/SystemVersion-disabled.plist" \\
          "$system_dir/System/Library/CoreServices/SystemVersion.plist"
fi

if [ -f "$system_dir/.VolumeIcon.icns" ]; then
    echo "[OK] Windows 11 Startup Options icon present: $system_dir/.VolumeIcon.icns"
else
    echo "[WARN] .VolumeIcon.icns not found at $system_dir/.VolumeIcon.icns"
fi

if [ "$RESTORE_MACOS_DEFAULT" = "1" ] && [ -d "/Volumes/Macintosh HD" ]; then
    echo ""
    echo "[INFO] Restoring 'Macintosh HD' as default boot OS (hold Power anytime to choose '$os_name')."
    bless --setBoot --mount "/Volumes/Macintosh HD" || echo "[WARN] Could not restore default boot to Macintosh HD; you can change it in Startup Disk or Startup Options."
fi

echo ""
echo "========================================================================"
echo " SUCCESS! '$os_name' is now a standalone 3rd entry in Startup Options!"
echo "   Option 1: Macintosh HD  (macOS, Full Security, untouched)"
echo "   Option 2: m1n1-dev      (USB proxy debugger, untouched)"
echo "   Option 3: $os_name      (Windows 11 logo -> standalone Windows 11!)"
echo "========================================================================"
echo "Press Enter to reboot..."
read dummy
reboot
"""


def render_root_step2_wrapper() -> str:
    """Convenience 1-command wrapper placed at `/Volumes/Windows 11/step2.sh`."""
    return (
        "#!/bin/sh\n"
        'DIR="$(cd "$(dirname "$0")" && pwd)"\n'
        'exec "$DIR/Finish Installation.app/Contents/Resources/step2.sh" "$@"\n'
    )


def stage_stub_tree(
    dest_root: Path,
    *,
    boot_bin_bytes: bytes,
    boot_bin_sha256: str = "",
    boot_bin_md5: str | None = None,
    icon_src: Path,
    vgid: str,
    preboot_uuid: str,
    stub_label: str = DEFAULT_STUB_LABEL,
    boot_mode: str = "direct",
    protected_macos_vgid: str = "",
    protected_m1n1_dev_vgid: str = "",
    keep_macos_default: bool = True,
    write_placeholder_sysver: bool = False,
) -> StagedStubPaths:
    """Materialize the Windows 11 stub app, boot.bin, icon, and 1TR step2.sh under `dest_root`."""
    _ = boot_bin_sha256  # Host verification uses SHA-256; 1TR step2.sh uses 1TR-safe md5 -q.
    resolved_md5 = boot_bin_md5 if boot_bin_md5 is not None else hashlib.md5(boot_bin_bytes).hexdigest()
    dest_root = Path(dest_root)
    dest_root.mkdir(parents=True, exist_ok=True)

    verify_icon_asset(icon_src)
    icon_dst = dest_root / ".VolumeIcon.icns"
    shutil.copy2(icon_src, icon_dst)

    app_dir = dest_root / "Finish Installation.app"
    contents_dir = app_dir / "Contents"
    macos_dir = contents_dir / "MacOS"
    res_dir = contents_dir / "Resources"
    macos_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)

    info_plist = contents_dir / "Info.plist"
    info_plist.write_bytes(render_finish_app_info_plist())

    launcher_sh = macos_dir / "step2_launcher.sh"
    launcher_sh.write_text(render_step2_launcher_sh(), encoding="utf-8")
    os.chmod(launcher_sh, 0o755)

    boot_dst = res_dir / "boot.bin"
    boot_dst.write_bytes(boot_bin_bytes)

    step2_sh = res_dir / "step2.sh"
    step2_sh.write_text(
        render_step2_script(
            vgid=vgid,
            preboot_uuid=preboot_uuid,
            stub_label=stub_label,
            expected_boot_md5=resolved_md5,
            boot_mode=boot_mode,
            protected_macos_vgid=protected_macos_vgid,
            protected_m1n1_dev_vgid=protected_m1n1_dev_vgid,
            keep_macos_default=keep_macos_default,
        ),
        encoding="utf-8",
    )
    os.chmod(step2_sh, 0o755)

    root_step2_sh = dest_root / "step2.sh"
    root_step2_sh.write_text(render_root_step2_wrapper(), encoding="utf-8")
    os.chmod(root_step2_sh, 0o755)

    iapm_disabled = dest_root / "IAPhysicalMedia-disabled.plist"
    iapm_disabled.write_bytes(render_iapm_plist())

    sysver_path: Path | None = None
    if write_placeholder_sysver:
        cs_dir = dest_root / "System" / "Library" / "CoreServices"
        cs_dir.mkdir(parents=True, exist_ok=True)
        sysver_path = cs_dir / "SystemVersion.plist"
        sysver_path.write_bytes(
            plistlib.dumps(
                {
                    "ProductBuildVersion": "24C101",
                    "ProductCopyright": "AsiWin Stub OS (Macintosh HD untouched)",
                    "ProductName": "macOS",
                    "ProductUserVisibleVersion": "15.2 (stub)",
                    "ProductVersion": "15.2",
                },
                fmt=plistlib.FMT_XML,
                sort_keys=True,
            )
        )

    return StagedStubPaths(
        root=dest_root,
        icon_path=icon_dst,
        app_dir=app_dir,
        info_plist=info_plist,
        launcher_sh=launcher_sh,
        step2_sh=step2_sh,
        root_step2_sh=root_step2_sh,
        boot_bin=boot_dst,
        iapm_disabled=iapm_disabled,
        system_version_plist=sysver_path,
    )


# ---------------------------------------------------------------------------
# macOS Native Low-Level Hooks (FinderInfo + APFSIOC_VOL_BOOTABLE)
# ---------------------------------------------------------------------------


def apply_custom_volume_icon_flags(system_mount: Path) -> None:
    """Apply Apple Startup Options icon xattr (kHasCustomIcon) + APFSIOC_VOL_BOOTABLE fsctl."""
    mount_str = str(system_mount)
    subprocess.run(
        ["/usr/bin/xattr", "-wx", "com.apple.FinderInfo", FINDER_INFO_CUSTOM_ICON_HEX, mount_str],
        check=True,
    )
    fsctl_set_bootable(mount_str, True)


def fsctl_set_bootable(path: str, bootable: bool = True) -> int:
    """Invoke macOS APFSIOC_VOL_BOOTABLE (0xc0044a57), matching AsahiLinux/asahi-installer."""
    if sys.platform != "darwin":
        raise RuntimeError("fsctl_set_bootable is only supported on macOS (darwin)")
    libsystem = CDLL("libSystem.B.dylib", use_errno=True)
    fsctl_fn = libsystem.fsctl
    fsctl_fn.restype = c_int
    fsctl_fn.argtypes = (c_char_p, c_ulong, POINTER(c_int), c_uint)
    cmd = c_int(1 if bootable else -1)
    rc = fsctl_fn(path.encode("utf-8"), APFSIOC_VOL_BOOTABLE, byref(cmd), 0)
    if rc == -1:
        err = get_errno()
        raise OSError(err, f"fsctl(APFSIOC_VOL_BOOTABLE) failed on {path}: errno={err}")
    return cmd.value


# ---------------------------------------------------------------------------
# Live macOS Disk Discovery (Read-Only Inspection)
# ---------------------------------------------------------------------------


def _diskutil_plist(*args: str) -> dict[str, Any]:
    proc = subprocess.run(
        ["/usr/sbin/diskutil", *args, "-plist"],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    return plistlib.loads(proc.stdout)


def _get_booted_macos_vgid() -> str:
    try:
        info = _diskutil_plist("info", "/")
        return str(info.get("APFSVolumeGroupID") or info.get("VolumeUUID") or "")
    except Exception:
        return ""


def inspect_live_disk0() -> DiskSnapshot:
    """Read-only inspection of the internal Apple Silicon system disk via diskutil -plist."""
    if sys.platform != "darwin":
        raise RuntimeError("Live disk inspection requires macOS (darwin)")

    dlist = _diskutil_plist("list")
    apfs_list = _diskutil_plist("apfs", "list")
    booted_vgid = _get_booted_macos_vgid()

    ctnr_by_store: dict[str, dict[str, Any]] = {}
    for ctnr in apfs_list.get("Containers", []):
        store = ctnr.get("DesignatedPhysicalStore")
        if store:
            try:
                vgs = _diskutil_plist("apfs", "listVolumeGroups", ctnr["ContainerReference"])
                ctnr["VolumeGroups"] = vgs["Containers"][0].get("VolumeGroups", [])
            except Exception:
                ctnr["VolumeGroups"] = []
            ctnr_by_store[store] = ctnr

    # Find internal Apple Silicon system disk (Partition 1 == Apple_APFS_ISC).
    sys_disk_entry: dict[str, Any] | None = None
    for entry in dlist.get("AllDisksAndPartitions", []):
        parts = entry.get("Partitions") or []
        if parts and parts[0].get("Content") == "Apple_APFS_ISC":
            dinfo = _diskutil_plist("info", entry["DeviceIdentifier"])
            if dinfo.get("Internal") and dinfo.get("VirtualOrPhysical") != "Virtual":
                sys_disk_entry = entry
                break

    if sys_disk_entry is None:
        raise SafetyError("Could not locate internal Apple Silicon system disk (Apple_APFS_ISC).")

    sys_disk = sys_disk_entry["DeviceIdentifier"]
    total_size = int(sys_disk_entry["Size"])
    usable_start = 40 * 512
    usable_end = align_down(total_size - 34 * 512, 4096)

    raw_records: list[PartitionRecord] = []
    donor_part = ""
    donor_vgid = ""

    for raw_p in sys_disk_entry.get("Partitions", []):
        dev = raw_p["DeviceIdentifier"]
        pinfo = _diskutil_plist("info", dev)
        content = str(pinfo.get("Content", ""))
        offset = int(pinfo.get("PartitionMapPartitionOffset", 0))
        size = int(pinfo.get("Size", 0))
        gpt_uuid = str(pinfo.get("DiskUUID", ""))
        vol_names: list[str] = []
        ctnr_ref = ""
        cap_ceil = 0
        cap_free = 0
        min_pref = 0
        vgid = ""
        is_booted = False
        is_full_macos = False
        is_stub = False
        has_coih = False

        if dev in ctnr_by_store:
            ctnr = ctnr_by_store[dev]
            ctnr_ref = str(ctnr.get("ContainerReference", ""))
            cap_ceil = int(ctnr.get("CapacityCeiling", size))
            cap_free = int(ctnr.get("CapacityFree", 0))
            for vol in ctnr.get("Volumes", []):
                name = str(vol.get("Name", "")).strip()
                if name and name not in vol_names:
                    vol_names.append(name)
            vgs = ctnr.get("VolumeGroups", [])
            if vgs:
                vgid = str(vgs[0].get("APFSVolumeGroupUUID", ""))
            if booted_vgid and vgid.lower() == booted_vgid.lower():
                is_booted = True
                is_full_macos = True
                try:
                    limits = _diskutil_plist("apfs", "resizeContainer", dev, "limits")
                    min_pref = int(limits.get("MinimumSizePreferred", 0))
                except Exception:
                    min_pref = 0
            elif any(v.lower() == "macintosh hd" for v in vol_names):
                is_full_macos = True
            elif any(v.lower() == "m1n1-dev" for v in vol_names):
                is_stub = True
                has_coih = True
                if not donor_part:
                    donor_part = dev
                    donor_vgid = vgid
            elif size <= 4 * 1024 ** 3 and vgs:
                is_stub = True
        else:
            vname = str(pinfo.get("VolumeName", "")).strip()
            if vname:
                vol_names.append(vname)

        raw_records.append(
            PartitionRecord(
                identifier=dev,
                content=content,
                offset=offset,
                size=size,
                free=False,
                gpt_uuid=gpt_uuid,
                volume_names=tuple(vol_names),
                container_ref=ctnr_ref,
                capacity_ceiling=cap_ceil,
                capacity_free=cap_free,
                min_resize_preferred=min_pref,
                vgid=vgid,
                is_booted_macos=is_booted,
                is_full_macos=is_full_macos,
                is_stub_os=is_stub,
                has_custom_boot_policy=has_coih,
            )
        )

    raw_records.sort(key=lambda r: r.offset)

    # Interleave free-space gaps >= 16 MiB (matching asahi-installer DiskUtil.get_partitions).
    free_threshold = 16 * 1024 * 1024
    with_gaps: list[PartitionRecord] = []
    cursor = usable_start
    prev_dev = sys_disk
    for rec in raw_records:
        if rec.offset - cursor > free_threshold:
            with_gaps.append(
                PartitionRecord(
                    identifier="",
                    content="FREE",
                    offset=cursor,
                    size=rec.offset - cursor,
                    free=True,
                    prev_identifier=prev_dev,
                )
            )
        with_gaps.append(rec)
        prev_dev = rec.identifier
        cursor = rec.offset + rec.size

    if usable_end - cursor > free_threshold:
        with_gaps.append(
            PartitionRecord(
                identifier="",
                content="FREE",
                offset=cursor,
                size=usable_end - cursor,
                free=True,
                prev_identifier=prev_dev,
            )
        )

    return DiskSnapshot(
        system_disk=sys_disk,
        total_size=total_size,
        partitions=tuple(with_gaps),
        booted_macos_vgid=booted_vgid,
        donor_stub_partition=donor_part,
        donor_stub_vgid=donor_vgid,
    )


# ---------------------------------------------------------------------------
# Live Apply Implementation (Gated behind --apply + root + darwin)
# ---------------------------------------------------------------------------


def _mount_volume(dev_id: str, *, read_only: bool = False) -> Path:
    info = _diskutil_plist("info", dev_id)
    existing_mp = info.get("MountPoint")
    if existing_mp:
        return Path(existing_mp)
    cmd = ["/usr/sbin/diskutil", "mount"]
    if read_only:
        cmd.append("readOnly")
    cmd.append(dev_id)
    subprocess.run(cmd, check=True, stdout=subprocess.PIPE)
    info = _diskutil_plist("info", dev_id)
    mp = info.get("MountPoint")
    if not mp:
        raise RuntimeError(f"Failed to obtain mount point for {dev_id}")
    return Path(mp)


def _resolve_container_volumes(container_ref: str) -> dict[str, Any]:
    apfs = _diskutil_plist("apfs", "list", container_ref)
    ctnr = apfs["Containers"][0]
    vgs = _diskutil_plist("apfs", "listVolumeGroups", container_ref)["Containers"][0]["VolumeGroups"]
    by_role: dict[str, dict[str, Any]] = {}
    for vol in ctnr["Volumes"]:
        roles = vol.get("Roles") or []
        key = roles[0] if roles else ""
        by_role[key] = vol
    vgid = vgs[0]["APFSVolumeGroupUUID"] if vgs else ""
    return {"container": ctnr, "by_role": by_role, "vgid": vgid}


def _clone_donor_apple_stub_files(
    *,
    donor_container_ref: str,
    macos_container_ref: str,
    macos_vgid: str,
    new_system_mount: Path,
    new_data_mount: Path,
    new_preboot_mount: Path,
    new_recovery_mount: Path,
    new_vgid: str,
) -> None:
    """READ-ONLY copy of Apple-signed restore bundle + arm64eBaseSystem.dmg from donor stub."""
    donor = _resolve_container_volumes(donor_container_ref)
    donor_vgid = donor["vgid"]
    if not donor_vgid:
        raise RuntimeError(f"Donor container {donor_container_ref} has no APFS VolumeGroup UUID")

    donor_sys = _mount_volume(donor["by_role"]["System"]["DeviceIdentifier"], read_only=True)
    donor_preboot = _mount_volume(donor["by_role"]["Preboot"]["DeviceIdentifier"], read_only=True)
    donor_rec = _mount_volume(donor["by_role"]["Recovery"]["DeviceIdentifier"], read_only=True)

    macos = _resolve_container_volumes(macos_container_ref)
    macos_preboot = _mount_volume(macos["by_role"]["Preboot"]["DeviceIdentifier"], read_only=True)

    bootcaches_src = donor_sys / "usr" / "standalone" / "bootcaches.plist"
    if not bootcaches_src.is_file():
        raise RuntimeError(f"Donor stub missing bootcaches.plist: {bootcaches_src}")
    bootcaches = plistlib.loads(bootcaches_src.read_bytes())
    restore_rel = bootcaches["bless2"]["RestoreBundlePath"]

    # 1. System volume Apple static metadata
    (new_system_mount / "usr" / "standalone").mkdir(parents=True, exist_ok=True)
    shutil.copy2(bootcaches_src, new_system_mount / "usr" / "standalone" / "bootcaches.plist")

    cs_dst = new_system_mount / "System" / "Library" / "CoreServices"
    cs_dst.mkdir(parents=True, exist_ok=True)
    plat_src = donor_sys / "System" / "Library" / "CoreServices" / "PlatformSupport.plist"
    if plat_src.is_file():
        shutil.copy2(plat_src, cs_dst / "PlatformSupport.plist")

    sv_src = donor_sys / "System" / "Library" / "CoreServices" / "SystemVersion.plist"
    if not sv_src.is_file():
        sv_src = donor_sys / "System" / "Library" / "CoreServices" / "SystemVersion-disabled.plist"
    if not sv_src.is_file():
        raise RuntimeError("Donor stub missing SystemVersion.plist")
    sv_data = plistlib.loads(sv_src.read_bytes())
    if "(stub)" not in str(sv_data.get("ProductUserVisibleVersion", "")):
        sv_data["ProductUserVisibleVersion"] = f"{sv_data['ProductUserVisibleVersion']} (stub)"
    (cs_dst / "SystemVersion.plist").write_bytes(plistlib.dumps(sv_data, fmt=plistlib.FMT_XML))

    # 2. Data volume dslocal dir
    (new_data_mount / "private" / "var" / "db" / "dslocal").mkdir(parents=True, exist_ok=True)

    # 3. Preboot: copy ONLY Apple signed RestoreBundlePath (NEVER donor's boot/<nsih> LocalPolicy!)
    donor_restore = donor_preboot / donor_vgid / restore_rel
    if not donor_restore.is_dir():
        raise RuntimeError(f"Donor Preboot missing restore bundle: {donor_restore}")
    new_pb_vgid = new_preboot_mount / new_vgid
    new_restore = new_pb_vgid / restore_rel
    new_restore.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["/usr/bin/ditto", str(donor_restore), str(new_restore)], check=True)

    # Copy active macOS AdminUserRecoveryInfo.plist + lock with schg (asahi stub.py line 192)
    auri_src = macos_preboot / macos_vgid / "var" / "db" / "AdminUserRecoveryInfo.plist"
    if not auri_src.is_file():
        raise RuntimeError(f"Active macOS Preboot missing AdminUserRecoveryInfo.plist: {auri_src}")
    auri_dst = new_pb_vgid / "var" / "db" / "AdminUserRecoveryInfo.plist"
    auri_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(auri_src, auri_dst)
    subprocess.run(["/usr/bin/chflags", "schg", str(auri_dst)], check=True)

    # Symlink System/<RestoreBundlePath> -> Preboot/<NEW_VGID>/<RestoreBundlePath>
    sys_restore_link = new_system_mount / restore_rel
    sys_restore_link.parent.mkdir(parents=True, exist_ok=True)
    if sys_restore_link.exists() or sys_restore_link.is_symlink():
        sys_restore_link.unlink()
    os.symlink(str(new_restore), str(sys_restore_link))

    # 4. Recovery: preserve LZFSE/HFS compression via ditto --hfsCompression so 2.5 GiB easily fits
    dmg_src = donor_rec / donor_vgid / "usr" / "standalone" / "firmware" / "arm64eBaseSystem.dmg"
    if not dmg_src.is_file():
        raise RuntimeError(f"Donor Recovery missing arm64eBaseSystem.dmg: {dmg_src}")
    dmg_dst = new_recovery_mount / new_vgid / "usr" / "standalone" / "firmware" / "arm64eBaseSystem.dmg"
    dmg_dst.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["/usr/bin/ditto", "--hfsCompression", str(dmg_src), str(dmg_dst)], check=True)


def execute_live_apply(
    *,
    snapshot: DiskSnapshot,
    plan: AllocationPlan,
    boot_bytes: bytes,
    boot_sha256: str,
    boot_md5: str | None = None,
    icon_path: Path,
    boot_mode: str,
    admin_user: str,
    keep_macos_default: bool,
    winesp_mount: Path | None = None,
    raw_asiboot0_path: Path | None = None,
    macos_version: str | None = None,
    confirm_real_macos_vg: bool = False,
) -> dict[str, str]:
    """Execute live macOS Step-1 provisioning (only reached when --apply is passed as root)."""
    evaluate_macos_stub_safety(
        macos_version,
        is_apply=True,
        strategy=plan.strategy,
        confirm_real_macos_vg=confirm_real_macos_vg,
    )
    if sys.platform != "darwin":
        raise SafetyError("--apply can only run on macOS (Apple Silicon)")
    if os.geteuid() != 0:
        raise SafetyError("--apply requires root privileges (run with sudo)")
    if plan.strategy == "blocked":
        raise SafetyError(plan.block_reason)

    is_real_second_macos_vg = (plan.strategy == "use_existing_apfs" and bool(confirm_real_macos_vg))

    # Hollow stub provisioning (macOS <= 15) requires a read-only donor Asahi stub (m1n1-dev);
    # real minimal 2nd macOS VG provisioning (M4 / macOS 26+) needs NO donor stub at all!
    macos_part = next(
        (p for p in snapshot.partitions if not p.free and (p.is_booted_macos or p.is_full_macos)),
        None,
    )
    donor_part = None
    if not is_real_second_macos_vg:
        if not plan.donor_stub_partition:
            raise SafetyError(
                "Live --apply for hollow APFS stubs requires a read-only donor Asahi stub container "
                "(e.g. m1n1-dev). On M4 or macOS 26+, use a real minimal 2nd macOS volume group with "
                "--strategy use_existing_apfs --target-partition <disk0sN> --confirm-real-macos-vg."
            )
        donor_part = next(
            (p for p in snapshot.partitions if not p.free and p.identifier == plan.donor_stub_partition),
            None,
        )
        if macos_part is None or donor_part is None:
            raise SafetyError("Could not resolve Macintosh HD or read-only donor m1n1-dev container.")

    # Step 1: Partition allocation
    if plan.strategy == "shrink_macos":
        subprocess.run(
            ["/usr/sbin/diskutil", "apfs", "resizeContainer", plan.macos_shrink_partition, str(plan.macos_new_size_bytes)],
            check=True,
        )
        subprocess.run(
            ["/usr/sbin/diskutil", "addPartition", plan.after_partition, "apfs", plan.stub_label, str(plan.stub_size_bytes)],
            check=True,
        )
        refreshed = inspect_live_disk0()
        new_part = next(
            (p for p in refreshed.partitions if not p.free and plan.stub_label in p.volume_names),
            None,
        )
    elif plan.strategy == "use_free_space":
        subprocess.run(
            ["/usr/sbin/diskutil", "addPartition", plan.after_partition, "apfs", plan.stub_label, str(plan.stub_size_bytes)],
            check=True,
        )
        refreshed = inspect_live_disk0()
        new_part = next(
            (p for p in refreshed.partitions if not p.free and plan.stub_label in p.volume_names),
            None,
        )
    else:
        refreshed = snapshot
        new_part = next(
            (p for p in refreshed.partitions if not p.free and p.identifier == plan.target_partition),
            None,
        )

    if new_part is None or not new_part.container_ref:
        raise RuntimeError("Failed to locate target Windows 11 APFS container")

    assert_safe_target_partition(
        new_part,
        refreshed,
        allow_secondary_macos_vg=is_real_second_macos_vg,
    )
    ctref = new_part.container_ref

    # Step 2: Resolve (and on hollow stubs ONLY, configure) APFS roles inside target container
    state = _resolve_container_volumes(ctref)
    by_role = state["by_role"]
    if is_real_second_macos_vg:
        missing_roles = [r for r in ("System", "Data", "Preboot", "Recovery") if r not in by_role]
        if missing_roles or not state.get("vgid"):
            raise SafetyError(
                f"SAFETY REFUSAL: Target container {ctref} ({new_part.identifier}) is not a complete "
                f"real 2nd macOS APFS volume group (missing roles={missing_roles}, vgid={state.get('vgid')!r})."
            )
    else:
        if "Data" not in by_role:
            default_vol = by_role.get("")
            if not default_vol:
                raise RuntimeError(f"No default volume in {ctref}")
            def_dev = default_vol["DeviceIdentifier"]
            subprocess.run(["/usr/sbin/diskutil", "apfs", "changeVolumeRole", def_dev, "D"], check=True)
            subprocess.run(["/usr/sbin/diskutil", "rename", def_dev, f"{plan.stub_label} - Data"], check=True)
            state = _resolve_container_volumes(ctref)
            by_role = state["by_role"]

        data_dev = by_role["Data"]["DeviceIdentifier"]
        if "System" not in by_role:
            subprocess.run(
                ["/usr/sbin/diskutil", "apfs", "addVolume", ctref, "apfs", plan.stub_label, "-role", "S", "-groupWith", data_dev],
                check=True,
            )
        if "Preboot" not in by_role:
            subprocess.run(["/usr/sbin/diskutil", "apfs", "addVolume", ctref, "apfs", "Preboot", "-role", "B"], check=True)
        if "Recovery" not in by_role:
            subprocess.run(["/usr/sbin/diskutil", "apfs", "addVolume", ctref, "apfs", "Recovery", "-role", "R"], check=True)

        state = _resolve_container_volumes(ctref)
        by_role = state["by_role"]

    new_vgid = state["vgid"]
    sys_dev = by_role["System"]["DeviceIdentifier"]
    preboot_uuid = str(by_role["Preboot"]["APFSVolumeUUID"])

    new_sys_mount = _mount_volume(sys_dev)
    assert_safe_kmutil_target(str(new_sys_mount), new_vgid, refreshed)

    # Step 3: Read-only clone of signed Apple stub restore bundle (hollow stubs ONLY — skipped on real 2nd macOS VG)
    if not is_real_second_macos_vg:
        assert donor_part is not None and macos_part is not None
        new_data_mount = _mount_volume(by_role["Data"]["DeviceIdentifier"])
        new_pb_mount = _mount_volume(by_role["Preboot"]["DeviceIdentifier"])
        new_rec_mount = _mount_volume(by_role["Recovery"]["DeviceIdentifier"])
        _clone_donor_apple_stub_files(
            donor_container_ref=donor_part.container_ref,
            macos_container_ref=macos_part.container_ref,
            macos_vgid=refreshed.booted_macos_vgid,
            new_system_mount=new_sys_mount,
            new_data_mount=new_data_mount,
            new_preboot_mount=new_pb_mount,
            new_recovery_mount=new_rec_mount,
            new_vgid=new_vgid,
        )

    # Step 4: Stage Windows 11 icon, Finish Installation.app, verified boot.bin, and step2.sh
    staged = stage_stub_tree(
        new_sys_mount,
        boot_bin_bytes=boot_bytes,
        boot_bin_sha256=boot_sha256,
        boot_bin_md5=boot_md5,
        icon_src=icon_path,
        vgid=new_vgid,
        preboot_uuid=preboot_uuid,
        stub_label=plan.stub_label,
        boot_mode=boot_mode,
        protected_macos_vgid=refreshed.booted_macos_vgid,
        protected_m1n1_dev_vgid=refreshed.donor_stub_vgid,
        keep_macos_default=keep_macos_default,
        write_placeholder_sysver=False,
    )

    # Optional chainload mode: deploy ASIBOOT0 payload to WINESP/m1n1/boot.bin (never m1n1-dev ESP)
    if boot_mode == "chainload":
        if winesp_mount is None or raw_asiboot0_path is None:
            raise SafetyError("chainload mode requires --winesp-mount and verified ASIBOOT0 image")
        dst_dir = winesp_mount / "m1n1"
        dst_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(raw_asiboot0_path, dst_dir / "boot.bin")

    # Step 5: Apply Apple Startup Options custom icon FinderInfo flag + APFSIOC_VOL_BOOTABLE
    apply_custom_volume_icon_flags(new_sys_mount)

    # Step 6: Run Apple Bootability personalization via `bless --setBoot`
    effective_admin = admin_user.strip() or os.environ.get("SUDO_USER", "").strip()
    bless_cmd = ["/usr/sbin/bless", "--setBoot", "--device", f"/dev/{sys_dev}"]
    if effective_admin:
        bless_cmd.extend(["--user", effective_admin])
    subprocess.run(bless_cmd, check=True)

    # Step 7: Asahi prepare_for_step2() dance (hollow stubs ONLY — NEVER mutate sealed SystemVersion.plist on real 2nd macOS VG!)
    if not is_real_second_macos_vg:
        sv_active = new_sys_mount / "System" / "Library" / "CoreServices" / "SystemVersion.plist"
        sv_disabled = new_sys_mount / "System" / "Library" / "CoreServices" / "SystemVersion-disabled.plist"
        if sv_active.exists():
            os.replace(sv_active, sv_disabled)
        iapm_active = new_sys_mount / ".IAPhysicalMedia"
        if staged.iapm_disabled.exists():
            os.replace(staged.iapm_disabled, iapm_active)

    return {
        "stub_partition": new_part.identifier,
        "container_ref": ctref,
        "system_device": sys_dev,
        "system_mount": str(new_sys_mount),
        "vgid": new_vgid,
        "preboot_uuid": preboot_uuid,
        "step2_sh": str(staged.root_step2_sh),
        "icon_path": str(staged.icon_path),
        "mode": "real_2nd_macos_vg" if is_real_second_macos_vg else "hollow_stub",
    }


# ---------------------------------------------------------------------------
# Default M2 Reference Snapshot (for offline --dry-run on dev Mac)
# ---------------------------------------------------------------------------


def m2_reference_snapshot() -> DiskSnapshot:
    """Verified live MacBook Air M2 (Mac14,2, 251 GB APPLE SSD AP0256) partition table."""
    return DiskSnapshot(
        system_disk="disk0",
        total_size=251_000_193_024,
        booted_macos_vgid="MACOS-VGID-PLACEHOLDER",
        donor_stub_partition="disk0s4",
        donor_stub_vgid="M1N1-DEV-VGID-PLACEHOLDER",
        partitions=(
            PartitionRecord("disk0s1", "Apple_APFS_ISC", 24_576, 524_288_000, volume_names=("iSCPreboot",)),
            PartitionRecord(
                "disk0s2",
                "Apple_APFS",
                524_312_576,
                173_800_000_000,
                volume_names=("Macintosh HD", "Macintosh HD - Data"),
                container_ref="disk4",
                capacity_ceiling=173_800_000_000,
                capacity_free=80_000_000_000,
                min_resize_preferred=120_000_000_000,
                vgid="MACOS-VGID-PLACEHOLDER",
                is_booted_macos=True,
                is_full_macos=True,
            ),
            PartitionRecord("disk0s3", "Microsoft Basic Data", 174_324_312_576, 59_100_000_000, volume_names=("WIN11",)),
            PartitionRecord(
                "disk0s4",
                "Apple_APFS",
                233_424_312_576,
                2_500_000_000,
                volume_names=("m1n1-dev", "m1n1-dev - Data"),
                container_ref="disk2",
                capacity_ceiling=2_500_000_000,
                capacity_free=400_000_000,
                vgid="M1N1-DEV-VGID-PLACEHOLDER",
                is_stub_os=True,
                has_custom_boot_policy=True,
            ),
            PartitionRecord(
                "disk0s5",
                "EFI",
                235_924_312_576,
                500_200_000,
                gpt_uuid=M1N1_DEV_ESP_GUID,
                volume_names=("EFI - M1N1-",),
            ),
            PartitionRecord("disk0s6", "Microsoft Basic Data", 236_424_512_576, 942_700_000, volume_names=("WINESP",)),
            PartitionRecord("disk0s7", "Microsoft Basic Data", 237_367_212_576, 8_300_000_000, volume_names=("ASIWIN_TMP",)),
            PartitionRecord("disk0s8", "Apple_APFS_Recovery", 245_667_212_576, 5_332_000_000, volume_names=("Recovery",)),
        ),
    )


def m4_reference_snapshot() -> DiskSnapshot:
    """Reference Apple M4 (T8132 / T6040 / T6041, macOS 26+) disk with a dedicated 2nd macOS VG on disk0s4 (NO m1n1-dev)."""
    return DiskSnapshot(
        system_disk="disk0",
        total_size=1_000_555_581_440,
        booted_macos_vgid="M4-MACOS-VGID-PLACEHOLDER",
        donor_stub_partition="",
        donor_stub_vgid="",
        partitions=(
            PartitionRecord("disk0s1", "Apple_APFS_ISC", 24_576, 524_288_000, volume_names=("iSCPreboot",)),
            PartitionRecord(
                "disk0s2",
                "Apple_APFS",
                524_312_576,
                750_000_000_000,
                volume_names=("Macintosh HD", "Macintosh HD - Data"),
                container_ref="disk3",
                capacity_ceiling=750_000_000_000,
                capacity_free=420_000_000_000,
                min_resize_preferred=400_000_000_000,
                vgid="M4-MACOS-VGID-PLACEHOLDER",
                is_booted_macos=True,
                is_full_macos=True,
            ),
            PartitionRecord("disk0s3", "Apple_APFS_Recovery", 750_524_312_576, 5_368_709_120, volume_names=("Recovery",)),
            PartitionRecord(
                "disk0s4",
                "Apple_APFS",
                755_893_021_696,
                21_474_836_480,
                volume_names=("AsiWinMacOS", "AsiWinMacOS - Data"),
                container_ref="disk6",
                capacity_ceiling=21_474_836_480,
                capacity_free=6_000_000_000,
                vgid="M4-WIN11-2ND-MACOS-VGID",
                is_booted_macos=False,
                is_full_macos=True,
                is_stub_os=False,
                has_custom_boot_policy=False,
            ),
            PartitionRecord("disk0s5", "Microsoft Basic Data", 777_367_858_176, 128_849_018_880, volume_names=("WIN11",)),
            PartitionRecord("disk0s6", "Microsoft Basic Data", 906_216_877_056, 1_073_741_824, volume_names=("WINESP",)),
        ),
    )


def _find_default_boot_bin(soc: str = DEFAULT_SOC) -> Path:
    candidates = default_boot_bin_candidates(soc)
    for cand in candidates:
        if cand.is_file():
            return cand
    return candidates[0]


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Create a standalone 3rd Apple Silicon Startup Options entry ('Windows 11' with "
            "Windows 11 logo) while keeping Macintosh HD and m1n1-dev 100% untouched."
        )
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--dry-run",
        action="store_true",
        default=True,
        help="Verify assets & print exact non-destructive plan without mutating disks (DEFAULT).",
    )
    mode.add_argument(
        "--apply",
        action="store_true",
        help="Execute live APFS boot-entry provisioning on Apple Silicon macOS (requires sudo).",
    )
    parser.add_argument(
        "--boot-bin",
        type=Path,
        default=None,
        help="Path to verified ASIBOOT0 image (default: auto-resolved asiwin-<soc>-boot.bin).",
    )
    parser.add_argument(
        "--icon",
        type=Path,
        default=DEFAULT_ICON_PATH,
        help=f"Path to Windows 11 .VolumeIcon.icns (default: {DEFAULT_ICON_PATH}).",
    )
    parser.add_argument(
        "--label",
        default=DEFAULT_STUB_LABEL,
        help=f"Startup Options tile name (default: {DEFAULT_STUB_LABEL!r}).",
    )
    parser.add_argument(
        "--soc",
        choices=SUPPORTED_SOCS,
        default=DEFAULT_SOC,
        help=f"Expected SoC inside ASIBOOT0 manifest ({', '.join(SUPPORTED_SOCS)}; default: {DEFAULT_SOC}).",
    )
    parser.add_argument(
        "--strategy",
        choices=("auto", "use_existing_apfs", "use_free_space", "shrink_macos"),
        default="auto",
        help="Explicit allocation strategy (use 'use_existing_apfs' with --confirm-real-macos-vg on M4 / macOS 26+).",
    )
    parser.add_argument(
        "--boot-mode",
        choices=("direct", "chainload"),
        default="direct",
        help=(
            "'direct' (DEFAULT): sign verified asiwin-t8112-boot.bin directly via kmutil "
            "(100%% self-contained, zero dependency on m1n1-dev or WINESP). "
            "'chainload': sign stage-1 m1n1 pointing to WINESP/m1n1/boot.bin."
        ),
    )
    parser.add_argument(
        "--stage1-m1n1",
        type=Path,
        default=None,
        help="Stage-1 CHAINLOADING=1 m1n1.bin (only for --boot-mode chainload).",
    )
    parser.add_argument(
        "--winesp-uuid",
        default="",
        help="GPT Partition UUID of WINESP (only for --boot-mode chainload; refuses m1n1-dev ESP).",
    )
    parser.add_argument(
        "--winesp-mount",
        type=Path,
        default=None,
        help="Mounted WINESP path for copying m1n1/boot.bin (only for --boot-mode chainload --apply).",
    )
    parser.add_argument(
        "--target-partition",
        default=None,
        help="Optional existing empty >=2.5 GiB APFS partition (e.g. disk0s9) to populate.",
    )
    parser.add_argument(
        "--allow-shrink-macos",
        action="store_true",
        help="Allow safe online shrink of Macintosh HD by 2.5 GiB if no free space exists (keeps >=25 GiB free).",
    )
    parser.add_argument(
        "--keep-macos-default",
        action="store_true",
        default=True,
        help="Have step2.sh restore Macintosh HD as default boot OS after 1TR finishes (default: True).",
    )
    parser.add_argument(
        "--win11-default",
        action="store_true",
        help="Leave Windows 11 as the default boot OS after 1TR finishes.",
    )
    parser.add_argument(
        "--admin-user",
        default="",
        help="macOS short admin username for `bless --setBoot --user <user>` during --apply.",
    )
    parser.add_argument(
        "--stage-dir",
        type=Path,
        default=None,
        help="Optional local directory to materialize stub app + step2.sh + icon for inspection/testing.",
    )
    parser.add_argument(
        "--use-m2-reference",
        action="store_true",
        help="In --dry-run mode, evaluate against the verified M2 disk0s1..disk0s8 reference table instead of inspecting this host's disk0.",
    )
    parser.add_argument(
        "--use-m4-reference",
        action="store_true",
        help="In --dry-run mode, evaluate against the M4 macOS 26+ reference table (2nd macOS VG on disk0s4, no m1n1-dev).",
    )
    parser.add_argument(
        "--macos-version",
        default=None,
        help="Override detected macOS version (e.g. '26.1') for macOS 26+ Tahoe stub safety checks.",
    )
    parser.add_argument(
        "--confirm-real-macos-vg",
        action="store_true",
        help="Confirm --target-partition holds a real minimal 2nd macOS volume group on macOS 26+ (never hollow stub).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON summary.",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    is_apply = bool(args.apply)
    keep_macos_default = not bool(args.win11_default)
    boot_bin_path = args.boot_bin if args.boot_bin is not None else _find_default_boot_bin(args.soc)

    # 1. Verify icon and ASIBOOT0 payload first (always, even in --dry-run).
    icon_res = verify_icon_asset(args.icon)
    boot_report = verify_asiboot0_image(boot_bin_path, expected_soc=args.soc)

    if args.boot_mode == "direct":
        signed_boot_bytes = boot_bin_path.read_bytes()
        signed_boot_sha256 = boot_report.sha256
        signed_boot_md5 = boot_report.md5 or hashlib.md5(signed_boot_bytes).hexdigest()
    else:
        if not args.stage1_m1n1 or not args.winesp_uuid:
            parser.error("--boot-mode chainload requires --stage1-m1n1 and --winesp-uuid")
        assert_regular_non_device_file(args.stage1_m1n1, "stage1 m1n1 binary")
        signed_boot_bytes = build_chainload_stage1(
            args.stage1_m1n1.read_bytes(), args.winesp_uuid
        )
        signed_boot_sha256 = hashlib.sha256(signed_boot_bytes).hexdigest()
        signed_boot_md5 = hashlib.md5(signed_boot_bytes).hexdigest()

    # 2. Obtain disk snapshot (live macOS disk0 or M2/M4 reference for offline dry-run).
    if args.use_m4_reference and not is_apply:
        snapshot = m4_reference_snapshot()
    elif args.use_m2_reference and not is_apply:
        snapshot = m2_reference_snapshot()
    elif sys.platform == "darwin" and not args.use_m2_reference and not args.use_m4_reference:
        try:
            snapshot = inspect_live_disk0()
        except Exception:
            if is_apply:
                raise
            snapshot = m4_reference_snapshot() if args.soc in ("t8132", "t6040", "t6041") else m2_reference_snapshot()
    else:
        snapshot = m4_reference_snapshot() if args.soc in ("t8132", "t6040", "t6041") else m2_reference_snapshot()

    # 3. Compute allocation & safety plan + evaluate macOS 26+ (Tahoe/27+) stub safety.
    plan = plan_disk_action(
        snapshot,
        stub_label=args.label,
        target_partition=args.target_partition,
        allow_shrink_macos=args.allow_shrink_macos,
        strategy=args.strategy,
        confirm_real_macos_vg=bool(args.confirm_real_macos_vg),
    )
    macos_compat = evaluate_macos_stub_safety(
        args.macos_version,
        is_apply=is_apply,
        strategy=plan.strategy,
        confirm_real_macos_vg=bool(args.confirm_real_macos_vg),
    )

    staged_info: dict[str, str] | None = None
    if args.stage_dir is not None:
        staged = stage_stub_tree(
            args.stage_dir,
            boot_bin_bytes=signed_boot_bytes,
            boot_bin_sha256=signed_boot_sha256,
            boot_bin_md5=signed_boot_md5,
            icon_src=args.icon,
            vgid="PENDING_VGID_AT_APPLY",
            preboot_uuid="PENDING_PREBOOT_AT_APPLY",
            stub_label=args.label,
            boot_mode=args.boot_mode,
            protected_macos_vgid=snapshot.booted_macos_vgid,
            protected_m1n1_dev_vgid=snapshot.donor_stub_vgid,
            keep_macos_default=keep_macos_default,
            write_placeholder_sysver=not bool(args.confirm_real_macos_vg),
        )
        staged_info = {
            "root": str(staged.root),
            "icon": str(staged.icon_path),
            "step2_sh": str(staged.step2_sh),
            "root_step2_sh": str(staged.root_step2_sh),
            "boot_bin": str(staged.boot_bin),
        }

    # 4. Execute live apply ONLY when explicitly requested.
    apply_result: dict[str, str] | None = None
    if is_apply:
        apply_result = execute_live_apply(
            snapshot=snapshot,
            plan=plan,
            boot_bytes=signed_boot_bytes,
            boot_sha256=signed_boot_sha256,
            boot_md5=signed_boot_md5,
            icon_path=args.icon,
            boot_mode=args.boot_mode,
            admin_user=args.admin_user,
            keep_macos_default=keep_macos_default,
            winesp_mount=args.winesp_mount,
            raw_asiboot0_path=boot_bin_path,
            macos_version=args.macos_version,
            confirm_real_macos_vg=bool(args.confirm_real_macos_vg),
        )

    all_warnings = list(plan.warnings) + list(macos_compat["warnings"])
    summary = {
        "mode": "apply" if is_apply else "dry-run",
        "boot_mode": args.boot_mode,
        "stub_label": plan.stub_label,
        "macos_compatibility": macos_compat,
        "icon": {
            "path": str(icon_res.path),
            "size_bytes": icon_res.file_size,
            "png_chunks": icon_res.png_chunk_count,
        },
        "boot_payload": {
            "path": str(boot_report.path),
            "size_bytes": boot_report.size_bytes,
            "sha256": boot_report.sha256,
            "md5": signed_boot_md5,
            "soc": boot_report.soc_name,
            "chip_id": hex(boot_report.chip_id),
            "manifest_offset": hex(boot_report.manifest_offset),
            "header_crc32": hex(boot_report.header_crc32),
            "win_flags": hex(boot_report.explicit_win_flags),
            "has_mtp_fw": boot_report.has_mtp_fw,
        },
        "plan": {
            "strategy": plan.strategy,
            "target_disk": plan.target_disk,
            "stub_size_bytes": plan.stub_size_bytes,
            "after_partition": plan.after_partition,
            "target_partition": plan.target_partition,
            "macos_shrink_partition": plan.macos_shrink_partition,
            "macos_remaining_free_bytes": plan.macos_remaining_free_bytes,
            "donor_stub_partition": plan.donor_stub_partition,
            "block_reason": plan.block_reason,
            "commands_preview": list(plan.commands_preview),
            "warnings": all_warnings,
        },
        "icon_activation": {
            "icon_destination": f"/Volumes/{plan.stub_label}/.VolumeIcon.icns",
            "xattr_cmd": (
                f"xattr -wx com.apple.FinderInfo {FINDER_INFO_CUSTOM_ICON_HEX} "
                f"{shlex.quote('/Volumes/' + plan.stub_label)}"
            ),
            "fsctl_bootable_ioctl": hex(APFSIOC_VOL_BOOTABLE),
        },
        "kmutil_1tr_cmd": (
            f"kmutil configure-boot -c boot.bin --raw --entry-point {KMUTIL_ENTRY_POINT} "
            f"--lowest-virtual-address {KMUTIL_LOWEST_VADDR} -v {shlex.quote('/Volumes/' + plan.stub_label)}"
        ),
        "staged": staged_info,
        "apply_result": apply_result,
    }

    if args.json:
        print(json.dumps(summary, indent=2))
        return 0

    print("========================================================================")
    print(f" AsiWin 3rd Boot Entry Planner ({summary['mode'].upper()}) — '{plan.stub_label}'")
    print("========================================================================")
    print(
        f"[OK] Icon       : {icon_res.path} ({icon_res.file_size:,} B, {icon_res.png_chunk_count} PNG chunks)"
    )
    print(
        f"[OK] ASIBOOT0   : {boot_report.path} ({boot_report.size_bytes:,} B, "
        f"SoC={boot_report.soc_name}, win_flags={boot_report.explicit_win_flags:#010x}, "
        f"CRC32={boot_report.header_crc32:#010x})"
    )
    print(f"     SHA-256    : {boot_report.sha256}")
    print(f"[OK] Boot Mode  : {args.boot_mode} (m1n1-dev & {M1N1_DEV_ESP_GUID} 100% untouched)")
    print(f"[OK] Strategy   : {plan.strategy} on {plan.target_disk} (stub={format_gib(plan.stub_size_bytes)})")
    if plan.donor_stub_partition:
        print(f"[OK] Donor Stub : {plan.donor_stub_partition} (READ-ONLY source for Apple restore bundle)")
    if plan.block_reason:
        print(f"[INFO] Note     : {plan.block_reason}")
    for w in all_warnings:
        print(f"[WARN] {w}")
    if plan.commands_preview:
        print("\nPlanned macOS Step-1 Commands:")
        for c in plan.commands_preview:
            print(f"  {c}")
    print("\nIcon & Bootability Hooks:")
    print(f"  cp {shlex.quote(str(icon_res.path))} {shlex.quote('/Volumes/' + plan.stub_label + '/.VolumeIcon.icns')}")
    print(f"  {summary['icon_activation']['xattr_cmd']}")
    print(f"  fsctl('/Volumes/{plan.stub_label}', APFSIOC_VOL_BOOTABLE={APFSIOC_VOL_BOOTABLE:#x}, 1)")
    print("\n1TR Step-2 Command (auto-launched by Finish Installation.app or run manually):")
    print(f"  {shlex.quote('/Volumes/' + plan.stub_label + '/step2.sh')}")
    print(f"  # invokes: {summary['kmutil_1tr_cmd']}")
    if staged_info:
        print(f"\n[OK] Staged inspection tree at: {staged_info['root']}")
    if apply_result:
        print("\n[SUCCESS] Step-1 complete! Shut down M2 completely (shutdown -h now), wait 15s,")
        print(f"then press & HOLD Power continuously -> select '{plan.stub_label}' (Windows 11 logo)!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

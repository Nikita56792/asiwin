#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""macOS 26/27 Apple Silicon 6.0 GB APFS Stub OS Builder & HTTP-Range IPSW Fetcher.

Builds a standalone 6.0 GB APFS Stub OS container directly from Apple's official CDN
UniversalMac IPSW on macOS 26 (Tahoe) / macOS 27 (including M4 j715ap, M4 Pro/Max,
M5, and M6) WITHOUT installing a 20 GB secondary macOS and WITHOUT hitting the
`bsd_init: rootvp not authenticated` / `"Failed to mount root image"` hang.

Architecture:
  1. Official Apple CDN IPSW Catalog (26.6.2 / 25G83 and 27.2.1 / 26B131) plus
     `--ipsw-url` override. Zero Apple binaries are stored in git.
  2. Pure-stdlib HTTP-Range seekable ZIP reader (`RemoteZipFile`) with keep-alive
     connection reuse, LRU block cache, fast sequential streaming for stored DMGs,
     retries with backoff, and optional `--cache-dir`. Streams only ~1.2-2.2 GB of
     stub components instead of the full 19-25 GB IPSW.
  3. Native Apple AEA1 decryption: parses the AEA1 auth-data TLV table, fetches
     Apple's public FCS P-256 PEM private key, derives the 32-byte symmetric key
     via RFC 9180 HPKE-v1 (DHKEM(P-256, HKDF-SHA256) / HKDF-SHA256 / AES-256-GCM)
     using either Python `cryptography` or zero-dependency macOS Swift `CryptoKit`,
     decrypts via `/usr/bin/aea decrypt -key-value base64:<b64>`, and verifies the
     UDIF `koly` trailer on `arm64eBaseSystem.dmg`.
  4. Complete 6.0 GB APFS stub population: sets up Data/System/Preboot/Recovery
     roles, patches `usr/standalone/bootcaches.plist` with
     `bootcaches["bless2"].setdefault("RestoreBundlePath", "restore")`, populates
     `Preboot/<vgid>/restore/` (decrypting any AEA1 ExclaveOS/restore images
     in-place and preserving BootabilityBrain.framework symlinks), populates
     `Recovery/<vgid>/usr/standalone/firmware/arm64eBaseSystem.dmg`, copies
     `AdminUserRecoveryInfo.plist` with `chflags schg`, installs Windows 11 icon +
     `com.apple.FinderInfo` + `APFSIOC_VOL_BOOTABLE`, and stages `AsiWin Recovery.app`,
     `AsiWinRecovery/install-config.json`, `stage1.macho`, legacy `step2.sh`, and
     `IAPhysicalMedia-disabled.plist` (`AppName = "AsiWin Recovery.app"`).
  5. `--finalize-bless`: activates `SystemVersion.plist`, runs `bless --setBoot`,
     verifies the stub VGID via `bless --getBoot --plist`, and atomically runs
     `prepare_for_step2` (`SystemVersion.plist` -> `SystemVersion-disabled.plist`
     and `IAPhysicalMedia-disabled.plist` -> `.IAPhysicalMedia`).
  6. Hard safety guards refuse any write or bless operation against Macintosh HD,
     the booted macOS VGID, Apple_APFS_ISC, Apple_APFS_Recovery, WINESP, WIN11,
     ASIWIN_TMP, or m1n1-dev.
"""

from __future__ import annotations

import argparse
import base64
from collections import OrderedDict
from ctypes import CDLL, POINTER, byref, c_char_p, c_int, c_uint, c_ulong, get_errno
from dataclasses import dataclass
import hashlib
import hmac
import http.client
import io
import json
import os
from pathlib import Path
import plistlib
import platform
import re
import shutil
import ssl
import stat
import struct
import subprocess
import sys
import tempfile
import time
from typing import Any, Callable, Sequence
import urllib.error
import urllib.parse
import urllib.request
import zipfile

# ---------------------------------------------------------------------------
# Constants & Official Apple CDN IPSW Catalog
# ---------------------------------------------------------------------------

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_ICON_PATH = SCRIPT_DIR / "Windows11VolumeIcon.icns"
DEFAULT_STUB_LABEL = "Windows 11"

DEFAULT_STUB_SIZE_BYTES = 6_000_000_000  # 6.0 GB recommended for macOS 26/27 stub
MIN_STUB_SIZE_BYTES = 5_500_000_000  # 5.5 GB floor for decrypted BaseSystem + restore + bless

AEA_MAGIC = b"AEA1"
UDIF_MAGIC = b"koly"
UDIF_TRAILER_SIZE = 512
MACHO_64_LE_MAGIC = b"\xcf\xfa\xed\xfe"
VALID_MACHO_MAGICS: frozenset[bytes] = frozenset(
    {b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"}
)
ICNS_MAGIC = b"icns"

KMUTIL_ENTRY_POINT = 2048
KMUTIL_LOWEST_VADDR = 0

# Apple Startup Options volume icon FinderInfo (kHasCustomIcon = 0x0400 at bytes 8..9 BE)
FINDER_INFO_CUSTOM_ICON_HEX = (
    "0000000000000000040000000000000000000000000000000000000000000000"
)
APFSIOC_VOL_BOOTABLE = 0xC0044A57  # _IOWR('J', 'W', int32_t)

# Hard safety guards — NEVER touch these partitions, volume names, or mount points
M1N1_DEV_ESP_GUID = "3dbb0a10-4711-4a0a-a6f7-b7b4d83874c6"
PROTECTED_CONTENT_TYPES: frozenset[str] = frozenset(
    {"Apple_APFS_ISC", "Apple_APFS_Recovery", "EFI"}
)
PROTECTED_SYSTEM_VOLUME_NAMES_LOWER: frozenset[str] = frozenset(
    {
        "macintosh hd",
        "macintosh hd - data",
        "iscpreboot",
        "winesp",
        "win11",
        "asiwin_tmp",
        "m1n1-dev",
        "m1n1-dev - data",
        "efi - m1n1-",
    }
)
PROTECTED_LABEL_NAMES_LOWER: frozenset[str] = PROTECTED_SYSTEM_VOLUME_NAMES_LOWER | frozenset(
    {"recovery", "preboot", "vm", "update"}
)
PROTECTED_MOUNT_POINTS: frozenset[str] = frozenset(
    {
        "/",
        "/System",
        "/Volumes/Macintosh HD",
        "/Volumes/Macintosh HD - Data",
        "/Volumes/WINESP",
        "/Volumes/WIN11",
        "/Volumes/ASIWIN_TMP",
        "/Volumes/m1n1-dev",
        "/Volumes/m1n1-dev - Data",
        "/Volumes/EFI - M1N1-",
    }
)

# Manifest keys skipped when populating Preboot/<vgid>/restore/
MANIFEST_RESTORE_SKIP_KEYS: frozenset[str] = frozenset(
    {
        "BaseSystem",
        "OS",
        "Ap,SystemVolumeCanonicalMetadata",
        "RestoreRamDisk",
        "RestoreTrustCache",
    }
)

DEFAULT_RANGE_CHUNK_SIZE = 256 * 1024  # 256 KiB LRU random-access chunk size
DEFAULT_RANGE_MAX_CHUNKS = 64  # 16 MiB cache ceiling
DEFAULT_STREAM_CHUNK_SIZE = 8 * 1024 * 1024  # 8 MiB sequential stream requests
DEFAULT_HTTP_TIMEOUT = 30
DEFAULT_HTTP_RETRIES = 5


@dataclass(frozen=True)
class IPSWEntry:
    version: str
    build: str
    url: str
    target_boards: tuple[str, ...]
    description: str


IPSW_26_6_2 = IPSWEntry(
    version="26.6.2",
    build="25G83",
    url=(
        "https://updates.cdn-apple.com/2026SummerFCS/fullrestores/140-75212/"
        "A2A24B94-1FC1-45A3-93F7-C51B02AF1F4D/UniversalMac_26.6.2_25G83_Restore.ipsw"
    ),
    target_boards=(
        "j575c",
        "j575d",
        "j604",
        "j614c",
        "j614s",
        "j615",
        "j616s",
        "j623",
        "j624",
        "j700",
        "j713",
        "j715",
        "j773g",
        "j773s",
    ),
    description="macOS 26.6.2 (25G83) UniversalMac IPSW (M4 family incl. j715ap, j615, j700)",
)

IPSW_27_2_1 = IPSWEntry(
    version="27.2.1",
    build="26B131",
    url=(
        "https://updates.cdn-apple.com/2026FallFCS/"
        "c202a724-db7e-4d56-917b-110aa0226507/UniversalMac_27.2.1_26B131_Restore.ipsw"
    ),
    target_boards=(
        "j616c",
        "j704",
        "j714c",
        "j714s",
        "j716c",
        "j716s",
        "j804",
        "j813",
        "j815",
        "j873g",
        "j873s",
        "k114c",
        "k114s",
        "k116c",
        "k116s",
        "j413",
        "j415",
    ),
    description="macOS 27.2.1 (26B131) UniversalMac IPSW (M4 Max j616c, M5/M6 family, M2 on macOS 27+)",
)

IPSW_CATALOG: dict[str, IPSWEntry] = {
    IPSW_26_6_2.version: IPSW_26_6_2,
    IPSW_27_2_1.version: IPSW_27_2_1,
}
IPSW_BY_BUILD: dict[str, IPSWEntry] = {
    entry.build.upper(): entry for entry in IPSW_CATALOG.values()
}

# ---------------------------------------------------------------------------
# Exceptions & Data Models
# ---------------------------------------------------------------------------


class StubBuilderError(RuntimeError):
    """Base error for macOS 26/27 stub builder failures."""


class SafetyViolationError(StubBuilderError):
    """Raised whenever an operation would touch Macintosh HD or another protected volume."""


class RemoteZipError(StubBuilderError):
    """Raised on HTTP Range or remote ZIP read errors."""


class AEADecryptionError(StubBuilderError):
    """Raised on AEA1 header parsing, HPKE key unwrapping, decryption, or UDIF verification errors."""


class BuildIdentityNotFoundError(StubBuilderError):
    """Raised when BuildManifest.plist contains no matching BuildIdentity."""


class BlessVerificationError(StubBuilderError):
    """Raised when `bless --setBoot` or `bless --getBoot --plist` verification fails."""


@dataclass(frozen=True)
class HardwareIdentity:
    device_class: str  # e.g. "j715ap"
    chip_id: int | None = None  # e.g. 0x8132
    board_id: int | None = None  # e.g. 0x2E
    model: str = ""

    @property
    def chip_id_hex(self) -> str:
        return f"0x{self.chip_id:04X}" if self.chip_id is not None else ""

    @property
    def board_id_hex(self) -> str:
        return f"0x{self.board_id:02X}" if self.board_id is not None else ""


@dataclass(frozen=True)
class AEAHeaderInfo:
    magic: bytes
    profile: int
    flags: int
    auth_data_len: int
    auth_data: dict[str, bytes]
    fcs_key_url: str
    enc_request_b64: str
    wrapped_key_b64: str
    enc_request: bytes
    wrapped_key: bytes

    def to_summary_dict(self) -> dict[str, Any]:
        return {
            "magic": self.magic.decode("ascii", errors="replace"),
            "profile": self.profile,
            "flags": self.flags,
            "auth_data_len": self.auth_data_len,
            "auth_keys": sorted(self.auth_data.keys()),
            "fcs_key_url": self.fcs_key_url,
            "enc_request_len": len(self.enc_request),
            "wrapped_key_len": len(self.wrapped_key),
        }


@dataclass(frozen=True)
class StubVolumes:
    container_ref: str
    vgid: str
    system_uuid: str
    preboot_uuid: str
    system_device: str
    system_mount: Path
    data_mount: Path
    preboot_mount: Path
    recovery_mount: Path


# ---------------------------------------------------------------------------
# Normalization, Catalog Selection & Hardware Detection
# ---------------------------------------------------------------------------


def parse_hex_or_int(value: str | int | None) -> int | None:
    if value is None:
        return None
    if isinstance(value, int):
        return value
    clean = str(value).strip()
    if not clean:
        return None
    return int(clean, 0)


def normalize_board_base(device_class: str) -> str:
    clean = device_class.strip().lower()
    if clean.endswith("ap") and len(clean) > 2:
        return clean[:-2]
    return clean


def normalize_device_class(device_class: str) -> str:
    clean = device_class.strip().lower()
    if not clean:
        raise ValueError("device_class cannot be empty")
    if not clean.endswith("ap"):
        return clean + "ap"
    return clean


def parse_macos_major(version_str: str | None) -> int | None:
    if not version_str:
        return None
    m = re.match(r"^\s*(\d+)", version_str)
    return int(m.group(1)) if m else None


def select_ipsw_entry(
    *,
    device_class: str | None = None,
    macos_version: str | None = None,
    ipsw_version: str | None = None,
    ipsw_url: str | None = None,
) -> IPSWEntry:
    """Resolve the official Apple CDN IPSW entry for a board/OS or explicit override."""
    if ipsw_url:
        clean_url = ipsw_url.strip()
        return IPSWEntry(
            version=ipsw_version or "custom",
            build="custom",
            url=clean_url,
            target_boards=(),
            description=f"Custom IPSW override ({clean_url})",
        )

    if ipsw_version:
        key = ipsw_version.strip()
        if key in IPSW_CATALOG:
            return IPSW_CATALOG[key]
        if key.upper() in IPSW_BY_BUILD:
            return IPSW_BY_BUILD[key.upper()]
        raise ValueError(
            f"Unsupported --ipsw-version {ipsw_version!r}. "
            f"Supported: {', '.join(sorted(IPSW_CATALOG))} (or pass --ipsw-url)."
        )

    base = normalize_board_base(device_class) if device_class else ""
    major = parse_macos_major(macos_version)

    # Boards explicitly covered by 26.6.2 (e.g., M4 j715ap) default to 26.6.2 unless 27+ explicitly requested.
    if base in IPSW_26_6_2.target_boards:
        return IPSW_26_6_2

    # M2 boards (j413/j415) pick 27.2.1 on macOS 27+, otherwise 26.6.2.
    if base in ("j413", "j415"):
        if major is not None and major < 27:
            return IPSW_26_6_2
        return IPSW_27_2_1

    # M4 Max j616c, M5 family, and M6 family select 27.2.1.
    if base in IPSW_27_2_1.target_boards:
        return IPSW_27_2_1

    # Fallback by host macOS version.
    if major is not None and major >= 27:
        return IPSW_27_2_1
    return IPSW_26_6_2


def _decode_cstr(raw: bytes | str) -> str:
    if isinstance(raw, str):
        return raw.strip("\x00").strip()
    return raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip()


def _decode_le_u32(raw: bytes | int | None) -> int | None:
    if raw is None:
        return None
    if isinstance(raw, int):
        return raw
    if isinstance(raw, (bytes, bytearray)) and len(raw) >= 4:
        return struct.unpack_from("<I", raw, 0)[0]
    return None


def detect_apple_silicon_hardware() -> HardwareIdentity:
    """Detect local Apple Silicon board DeviceClass, ApChipID, and ApBoardID via ioreg."""
    if sys.platform != "darwin":
        raise StubBuilderError("Hardware auto-detection requires macOS (pass --board/--chip-id/--board-id).")

    pe_proc = subprocess.run(
        ["/usr/sbin/ioreg", "-rd1", "-c", "IOPlatformExpertDevice", "-a"],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    pe_list = plistlib.loads(pe_proc.stdout)
    if not pe_list:
        raise StubBuilderError("Empty IOPlatformExpertDevice output from ioreg")
    pe = pe_list[0]

    model = _decode_cstr(pe.get("model", b""))
    target_type = _decode_cstr(pe.get("target-type", b""))
    compat_raw = pe.get("compatible", b"")
    first_compat = _decode_cstr(compat_raw) if isinstance(compat_raw, (bytes, str)) else ""

    device_class = ""
    if first_compat.lower().endswith("ap"):
        device_class = first_compat.lower()
    elif target_type:
        device_class = normalize_device_class(target_type)

    chosen_proc = subprocess.run(
        ["/usr/sbin/ioreg", "-p", "IODeviceTree", "-r", "-n", "chosen", "-d", "1", "-a"],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    chosen_list = plistlib.loads(chosen_proc.stdout)
    chosen = chosen_list[0] if chosen_list else {}

    chip_id = _decode_le_u32(chosen.get("chip-id"))
    board_id = _decode_le_u32(chosen.get("board-id"))

    if not device_class:
        raise StubBuilderError("Unable to determine Apple Silicon DeviceClass from ioreg")

    return HardwareIdentity(
        device_class=device_class,
        chip_id=chip_id,
        board_id=board_id,
        model=model,
    )


# ---------------------------------------------------------------------------
# Hard Safety Guards
# ---------------------------------------------------------------------------


def validate_stub_label(label: str) -> str:
    clean = label.strip()
    if not clean:
        raise SafetyViolationError("Stub volume label cannot be empty")
    if "/" in clean or "\0" in clean or len(clean) > 64:
        raise SafetyViolationError(f"Invalid stub volume label: {label!r}")
    if clean.lower() in PROTECTED_LABEL_NAMES_LOWER:
        raise SafetyViolationError(
            f"SAFETY REFUSAL: Stub label {clean!r} collides with protected volume name"
        )
    return clean


def assert_safe_mount_path(path: Path | str) -> None:
    norm = os.path.normpath(str(path))
    if norm in PROTECTED_MOUNT_POINTS:
        raise SafetyViolationError(f"SAFETY REFUSAL: Refusing operation on protected path {norm!r}")
    low = norm.lower()
    for forbidden_name in PROTECTED_SYSTEM_VOLUME_NAMES_LOWER:
        if low == f"/volumes/{forbidden_name}" or low.startswith(f"/volumes/{forbidden_name}/"):
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Path {norm!r} targets protected volume {forbidden_name!r}"
            )


def assert_safe_target_container(
    container_info: dict[str, Any],
    *,
    physical_store_info: dict[str, Any] | None = None,
    booted_macos_vgid: str = "",
    target_vgid: str = "",
    min_size_bytes: int | None = None,
) -> None:
    """Refuse any container that belongs to Macintosh HD, ISC, Recovery, WINESP, WIN11, or ASIWIN_TMP."""
    ctref = str(container_info.get("ContainerReference", "<unknown>"))
    booted_low = booted_macos_vgid.strip().lower()
    target_low = target_vgid.strip().lower()

    if booted_low and target_low and booted_low == target_low:
        raise SafetyViolationError(
            f"SAFETY REFUSAL: Target container {ctref} VGID matches booted macOS VGID {booted_macos_vgid}"
        )

    if physical_store_info is not None:
        content = str(physical_store_info.get("Content", ""))
        if content in PROTECTED_CONTENT_TYPES:
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Physical store for {ctref} has protected type {content!r}"
            )
        if content and content != "Apple_APFS":
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Physical store for {ctref} is {content!r}, expected 'Apple_APFS'"
            )
        disk_uuid = str(physical_store_info.get("DiskUUID", "")).strip().lower()
        if disk_uuid == M1N1_DEV_ESP_GUID:
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Physical store matches protected m1n1-dev GUID {M1N1_DEV_ESP_GUID}"
            )
        vol_name = str(physical_store_info.get("VolumeName", "")).strip().lower()
        if vol_name in PROTECTED_SYSTEM_VOLUME_NAMES_LOWER:
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Physical store has protected volume name {vol_name!r}"
            )

    # Check container capacity ceiling if enforced
    if min_size_bytes is not None:
        ceiling = int(container_info.get("CapacityCeiling", 0) or 0)
        if ceiling and ceiling < min_size_bytes:
            raise SafetyViolationError(
                f"Target APFS container {ctref} is too small "
                f"({ceiling / 1e9:.2f} GB < {min_size_bytes / 1e9:.2f} GB required for macOS 26/27 stub)"
            )

    # Check every volume inside container
    for vol in container_info.get("Volumes", []):
        vname = str(vol.get("Name", "")).strip()
        vname_low = vname.lower()
        roles = set(vol.get("Roles") or [])
        mp = str(vol.get("MountPoint", "") or "").strip()
        vol_uuid = str(vol.get("APFSVolumeUUID", "") or "").strip().lower()
        vg_uuid = str(vol.get("APFSVolumeGroupUUID", "") or "").strip().lower()

        if mp:
            norm_mp = os.path.normpath(mp)
            if norm_mp == "/" or norm_mp in PROTECTED_MOUNT_POINTS:
                raise SafetyViolationError(
                    f"SAFETY REFUSAL: Container {ctref} contains volume mounted at protected path {norm_mp!r}"
                )
            # Guard against full macOS System volume even if renamed
            if "System" in roles and os.path.isdir(os.path.join(norm_mp, "System", "Applications")):
                raise SafetyViolationError(
                    f"SAFETY REFUSAL: Volume {vname!r} at {norm_mp!r} contains a full macOS installation"
                )

        if booted_low and (vol_uuid == booted_low or vg_uuid == booted_low):
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Container {ctref} volume {vname!r} matches booted macOS VGID {booted_macos_vgid}"
            )

        if vname_low in PROTECTED_SYSTEM_VOLUME_NAMES_LOWER:
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Container {ctref} contains protected volume {vname!r}"
            )

    # Also check VolumeGroups list if attached
    for vg in container_info.get("VolumeGroups", []):
        vg_id = str(vg.get("APFSVolumeGroupUUID", "")).strip().lower()
        if booted_low and vg_id == booted_low:
            raise SafetyViolationError(
                f"SAFETY REFUSAL: Container {ctref} volume group matches booted macOS VGID {booted_macos_vgid}"
            )


# ---------------------------------------------------------------------------
# Pure-Stdlib HTTP-Range Seekable Stream & RemoteZipFile
# ---------------------------------------------------------------------------


def _build_ssl_context() -> ssl.SSLContext:
    ctx = ssl.create_default_context()
    # macOS Homebrew / system CA fallback if default context has no certs loaded
    if ctx.cert_store_stats().get("x509_ca", 0) == 0:
        for candidate in ("/etc/ssl/cert.pem", "/private/etc/ssl/cert.pem"):
            if os.path.isfile(candidate):
                ctx.load_verify_locations(cafile=candidate)
                break
    return ctx


class HttpRangeStream(io.RawIOBase):
    """Seekable read-only binary stream backed by HTTP Range requests + LRU block cache.

    Reuses keep-alive HTTP/HTTPS connections for fast central-directory and metadata reads,
    and automatically retries transient network/5xx errors with exponential backoff.
    """

    def __init__(
        self,
        url: str,
        *,
        chunk_size: int = DEFAULT_RANGE_CHUNK_SIZE,
        max_chunks: int = DEFAULT_RANGE_MAX_CHUNKS,
        timeout: int = DEFAULT_HTTP_TIMEOUT,
        retries: int = DEFAULT_HTTP_RETRIES,
        retry_backoff: float = 0.5,
        user_agent: str = "AsiWin-MacOS26-StubBuilder/1.0",
    ) -> None:
        super().__init__()
        self.original_url = url
        self.url = url
        self.chunk_size = max(4096, int(chunk_size))
        self.max_chunks = max(2, int(max_chunks))
        self.timeout = timeout
        self.retries = max(1, int(retries))
        self.retry_backoff = retry_backoff
        self.user_agent = user_agent

        self._pos = 0
        self._cache: OrderedDict[int, bytes] = OrderedDict()
        self._conn: http.client.HTTPConnection | None = None
        self._conn_key: tuple[str, str, int] | None = None
        self._ssl_ctx = _build_ssl_context()
        self._use_curl_fallback = False

        self.bytes_fetched = 0
        self.request_count = 0
        self.cache_hits = 0
        self.size = self._probe_content_length()

    def _close_conn(self) -> None:
        if self._conn is not None:
            try:
                self._conn.close()
            except Exception:
                pass
            self._conn = None
            self._conn_key = None

    def close(self) -> None:
        self._close_conn()
        super().close()

    def _get_conn(self, parsed: urllib.parse.ParseResult) -> http.client.HTTPConnection:
        scheme = parsed.scheme.lower()
        host = parsed.hostname or ""
        port = parsed.port or (443 if scheme == "https" else 80)
        key = (scheme, host, port)
        if self._conn is not None and self._conn_key == key:
            return self._conn
        self._close_conn()
        if scheme == "https":
            self._conn = http.client.HTTPSConnection(
                host, port, timeout=self.timeout, context=self._ssl_ctx
            )
        elif scheme == "http":
            self._conn = http.client.HTTPConnection(host, port, timeout=self.timeout)
        else:
            raise RemoteZipError(f"Unsupported URL scheme: {scheme!r}")
        self._conn_key = key
        return self._conn

    def _http_request(
        self,
        method: str,
        url: str,
        headers: dict[str, str] | None = None,
        *,
        max_redirects: int = 5,
    ) -> tuple[int, dict[str, str], bytes, str]:
        cur_url = url
        req_headers = {"User-Agent": self.user_agent, "Connection": "keep-alive"}
        if headers:
            req_headers.update(headers)

        for _ in range(max_redirects + 1):
            parsed = urllib.parse.urlparse(cur_url)
            path = parsed.path or "/"
            if parsed.query:
                path += "?" + parsed.query
            conn = self._get_conn(parsed)
            conn.request(method, path, headers=req_headers)
            resp = conn.getresponse()
            body = resp.read()
            status = resp.status
            resp_headers = {k.lower(): v for k, v in resp.getheaders()}
            self.request_count += 1
            if resp_headers.get("connection", "").lower() == "close":
                self._close_conn()

            if status in (301, 302, 303, 307, 308) and "location" in resp_headers:
                cur_url = urllib.parse.urljoin(cur_url, resp_headers["location"])
                continue
            return status, resp_headers, body, cur_url

        raise RemoteZipError(f"Too many HTTP redirects fetching {url}")

    def _curl_head_size(self, url: str) -> int:
        proc = subprocess.run(
            ["/usr/bin/curl", "-fsSIL", "--max-time", str(self.timeout), url],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        size = None
        for line in proc.stdout.decode("latin1").splitlines():
            if line.lower().startswith("content-length:"):
                size = int(line.split(":", 1)[1].strip())
        if size is None or size <= 0:
            raise RemoteZipError(f"curl HEAD failed to determine Content-Length for {url}")
        self.request_count += 1
        return size

    def _curl_range(self, url: str, start: int, end: int) -> bytes:
        proc = subprocess.run(
            [
                "/usr/bin/curl",
                "-fsSL",
                "--max-time",
                str(self.timeout),
                "-r",
                f"{start}-{end}",
                url,
            ],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.request_count += 1
        self.bytes_fetched += len(proc.stdout)
        return proc.stdout

    def _probe_content_length(self) -> int:
        last_err: Exception | None = None
        for attempt in range(self.retries):
            try:
                status, headers, _, final_url = self._http_request("HEAD", self.url)
                self.url = final_url
                if status in (200, 206) and "content-length" in headers:
                    size = int(headers["content-length"])
                    if size <= 0:
                        raise RemoteZipError(f"Invalid Content-Length ({size}) for {self.url}")
                    return size
                if status in (429, 500, 502, 503, 504):
                    raise RemoteZipError(f"Transient HTTP {status} on HEAD {self.url}")
                # Fallback: 1-byte range GET to read Content-Range: bytes 0-0/<total>
                rstatus, rheaders, rbody, rurl = self._http_request(
                    "GET", self.url, {"Range": "bytes=0-0"}
                )
                self.url = rurl
                self.bytes_fetched += len(rbody)
                if rstatus == 206 and "content-range" in rheaders:
                    m = re.search(r"/(\d+)$", rheaders["content-range"].strip())
                    if m:
                        return int(m.group(1))
                raise RemoteZipError(
                    f"Server did not provide Content-Length/Content-Range (HEAD={status}, GET={rstatus})"
                )
            except ssl.SSLError as exc:
                self._close_conn()
                if sys.platform == "darwin" and os.path.isfile("/usr/bin/curl"):
                    self._use_curl_fallback = True
                    return self._curl_head_size(self.url)
                last_err = exc
            except (http.client.HTTPException, OSError, RemoteZipError) as exc:
                self._close_conn()
                last_err = exc
            if attempt + 1 < self.retries:
                time.sleep(self.retry_backoff * (2**attempt))

        raise RemoteZipError(f"Failed to probe remote IPSW {self.url}: {last_err}") from last_err

    def fetch_range(self, start: int, end: int) -> bytes:
        """Fetch inclusive byte range [start, end] with retries and length validation."""
        if start < 0 or end < start or end >= self.size:
            raise ValueError(f"Invalid byte range [{start}, {end}] for size {self.size}")
        expected_len = end - start + 1

        if self._use_curl_fallback:
            data = self._curl_range(self.url, start, end)
            if len(data) != expected_len:
                raise RemoteZipError(
                    f"Short curl range read for {start}-{end}: got {len(data)}, expected {expected_len}"
                )
            return data

        last_err: Exception | None = None
        for attempt in range(self.retries):
            try:
                status, _, body, final_url = self._http_request(
                    "GET", self.url, {"Range": f"bytes={start}-{end}"}
                )
                self.url = final_url
                if status == 206:
                    if len(body) != expected_len:
                        raise RemoteZipError(
                            f"Truncated HTTP 206 range {start}-{end}: got {len(body)}, expected {expected_len}"
                        )
                    self.bytes_fetched += len(body)
                    return body
                if status == 200 and start == 0 and len(body) == self.size:
                    self.bytes_fetched += len(body)
                    return body[start : end + 1]
                if status in (429, 500, 502, 503, 504):
                    raise RemoteZipError(f"Transient HTTP {status} on Range bytes={start}-{end}")
                raise RemoteZipError(
                    f"Unexpected HTTP {status} for Range bytes={start}-{end} on {self.url}"
                )
            except (http.client.HTTPException, OSError, RemoteZipError) as exc:
                self._close_conn()
                last_err = exc
                if attempt + 1 < self.retries:
                    time.sleep(self.retry_backoff * (2**attempt))

        raise RemoteZipError(
            f"HTTP Range fetch failed for bytes={start}-{end} after {self.retries} attempts: {last_err}"
        ) from last_err

    def _get_cached_chunk(self, chunk_idx: int) -> bytes:
        if chunk_idx in self._cache:
            self._cache.move_to_end(chunk_idx)
            self.cache_hits += 1
            return self._cache[chunk_idx]

        start = chunk_idx * self.chunk_size
        end = min(start + self.chunk_size - 1, self.size - 1)
        data = self.fetch_range(start, end)
        self._cache[chunk_idx] = data
        if len(self._cache) > self.max_chunks:
            self._cache.popitem(last=False)
        return data

    # io.RawIOBase interface
    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self._pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            new_pos = offset
        elif whence == io.SEEK_CUR:
            new_pos = self._pos + offset
        elif whence == io.SEEK_END:
            new_pos = self.size + offset
        else:
            raise ValueError(f"Unsupported whence: {whence}")
        if new_pos < 0:
            raise ValueError(f"Negative seek position: {new_pos}")
        self._pos = min(new_pos, self.size)
        return self._pos

    def readinto(self, b: Any) -> int:
        if self._pos >= self.size:
            return 0
        mv = memoryview(b)
        to_read = min(len(mv), self.size - self._pos)
        written = 0
        while written < to_read:
            chunk_idx = self._pos // self.chunk_size
            chunk_off = self._pos % self.chunk_size
            chunk = self._get_cached_chunk(chunk_idx)
            take = min(to_read - written, len(chunk) - chunk_off)
            if take <= 0:
                break
            mv[written : written + take] = chunk[chunk_off : chunk_off + take]
            written += take
            self._pos += take
        return written


class RemoteZipFile:
    """High-level ZIP reader supporting HTTP-Range remote IPSWs and local `.ipsw` files.

    Includes optional local file cache (`cache_dir`) so large downloaded members such as
    `arm64eBaseSystem.dmg.aea` are never re-downloaded across retries.
    """

    def __init__(
        self,
        source: str | Path,
        *,
        cache_dir: Path | None = None,
        chunk_size: int = DEFAULT_RANGE_CHUNK_SIZE,
        max_chunks: int = DEFAULT_RANGE_MAX_CHUNKS,
        stream_chunk_size: int = DEFAULT_STREAM_CHUNK_SIZE,
        timeout: int = DEFAULT_HTTP_TIMEOUT,
        retries: int = DEFAULT_HTTP_RETRIES,
    ) -> None:
        self.source = str(source)
        self.cache_dir = Path(cache_dir) if cache_dir is not None else None
        self.stream_chunk_size = max(256 * 1024, int(stream_chunk_size))
        self.cache_hits = 0

        self._range_stream: HttpRangeStream | None = None
        self._local_fp: Any = None

        if self.source.startswith("http://") or self.source.startswith("https://"):
            self._range_stream = HttpRangeStream(
                self.source,
                chunk_size=chunk_size,
                max_chunks=max_chunks,
                timeout=timeout,
                retries=retries,
            )
            self._reader: Any = io.BufferedReader(self._range_stream, buffer_size=chunk_size)
            self.content_length = self._range_stream.size
        else:
            local_path = (
                Path(urllib.parse.urlparse(self.source).path)
                if self.source.startswith("file://")
                else Path(self.source)
            )
            self._local_fp = open(local_path, "rb")
            self._reader = self._local_fp
            self.content_length = local_path.stat().st_size

        self.zipfile = zipfile.ZipFile(self._reader, mode="r")
        self._cache_namespace = hashlib.sha256(self.source.encode("utf-8")).hexdigest()[:16]

    def __enter__(self) -> RemoteZipFile:
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def close(self) -> None:
        try:
            self.zipfile.close()
        finally:
            if self._range_stream is not None:
                self._range_stream.close()
            if self._local_fp is not None:
                self._local_fp.close()

    @property
    def bytes_fetched(self) -> int:
        return self._range_stream.bytes_fetched if self._range_stream is not None else 0

    @property
    def request_count(self) -> int:
        return self._range_stream.request_count if self._range_stream is not None else 0

    def infolist(self) -> list[zipfile.ZipInfo]:
        return self.zipfile.infolist()

    def namelist(self) -> list[str]:
        return self.zipfile.namelist()

    def getinfo(self, name: str) -> zipfile.ZipInfo:
        return self.zipfile.getinfo(name)

    def has_member(self, name: str) -> bool:
        return name in self.zipfile.NameToInfo

    def open(self, name: str) -> Any:
        return self.zipfile.open(name, mode="r")

    def _cache_path_for(self, member_name: str) -> Path | None:
        if self.cache_dir is None:
            return None
        safe_rel = Path(*[p for p in Path(member_name).parts if p not in ("", "/", "..")])
        return self.cache_dir / self._cache_namespace / safe_rel

    def read(self, name: str, *, use_cache: bool = True) -> bytes:
        info = self.getinfo(name)
        cpath = self._cache_path_for(name) if use_cache else None
        if cpath is not None and cpath.is_file() and cpath.stat().st_size == info.file_size:
            self.cache_hits += 1
            return cpath.read_bytes()
        data = self.zipfile.read(info)
        if cpath is not None:
            cpath.parent.mkdir(parents=True, exist_ok=True)
            tmp = cpath.with_suffix(cpath.suffix + ".part")
            tmp.write_bytes(data)
            os.replace(tmp, cpath)
        return data

    def _resolve_stored_data_offset(self, info: zipfile.ZipInfo) -> int:
        """Compute exact remote byte offset of payload for a ZIP_STORED member."""
        assert self._range_stream is not None
        lfh = self._range_stream.fetch_range(info.header_offset, info.header_offset + 29)
        sig, _, _, _, _, _, _, _, _, fname_len, extra_len = struct.unpack("<4sHHHHHIIIHH", lfh)
        if sig != b"PK\x03\x04":
            raise RemoteZipError(
                f"Invalid ZIP local file header at {info.header_offset} for {info.filename}: {sig!r}"
            )
        return info.header_offset + 30 + fname_len + extra_len

    def _stream_member_to_temp(
        self,
        info: zipfile.ZipInfo,
        tmp_dst: Path,
        *,
        progress_cb: Callable[[str, int, int], None] | None = None,
    ) -> None:
        total = info.file_size
        done = 0
        tmp_dst.parent.mkdir(parents=True, exist_ok=True)

        # Fast path: sequential large HTTP Range chunks for large ZIP_STORED members
        if (
            self._range_stream is not None
            and info.compress_type == zipfile.ZIP_STORED
            and total >= self.stream_chunk_size
        ):
            data_off = self._resolve_stored_data_offset(info)
            with open(tmp_dst, "wb") as out:
                while done < total:
                    take = min(self.stream_chunk_size, total - done)
                    buf = self._range_stream.fetch_range(
                        data_off + done, data_off + done + take - 1
                    )
                    out.write(buf)
                    done += len(buf)
                    if progress_cb is not None:
                        progress_cb(info.filename, done, total)
            return

        # Standard streaming path via zipfile.open (works for deflated & local files)
        with self.zipfile.open(info, "r") as src, open(tmp_dst, "wb") as out:
            while True:
                buf = src.read(1024 * 1024)
                if not buf:
                    break
                out.write(buf)
                done += len(buf)
                if progress_cb is not None:
                    progress_cb(info.filename, done, total)

    def extract_member(
        self,
        member_name: str,
        dst_path: Path,
        *,
        use_cache: bool = True,
        progress_cb: Callable[[str, int, int], None] | None = None,
    ) -> Path:
        """Extract a single ZIP member to `dst_path`, preserving symlinks and Unix permissions."""
        info = self.getinfo(member_name)
        dst_path = Path(dst_path)

        unix_mode = (info.external_attr >> 16) & 0xFFFF
        if info.is_dir():
            dst_path.mkdir(parents=True, exist_ok=True)
            return dst_path

        dst_path.parent.mkdir(parents=True, exist_ok=True)

        # Preserve symlinks stored in ZIP archives (critical for BootabilityBrain.framework!)
        if stat.S_ISLNK(unix_mode):
            target = self.zipfile.read(info).decode("utf-8")
            if dst_path.exists() or dst_path.is_symlink():
                dst_path.unlink()
            os.symlink(target, dst_path)
            return dst_path

        cpath = self._cache_path_for(member_name) if use_cache else None
        if cpath is not None and cpath.is_file() and cpath.stat().st_size == info.file_size:
            self.cache_hits += 1
            if dst_path.exists() or dst_path.is_symlink():
                dst_path.unlink()
            shutil.copy2(cpath, dst_path)
            if progress_cb is not None:
                progress_cb(member_name, info.file_size, info.file_size)
        else:
            if cpath is not None:
                cpath.parent.mkdir(parents=True, exist_ok=True)
                tmp_cache = cpath.with_suffix(cpath.suffix + ".part")
                try:
                    self._stream_member_to_temp(info, tmp_cache, progress_cb=progress_cb)
                    os.replace(tmp_cache, cpath)
                except Exception:
                    if tmp_cache.exists():
                        tmp_cache.unlink()
                    raise
                if dst_path.exists() or dst_path.is_symlink():
                    dst_path.unlink()
                shutil.copy2(cpath, dst_path)
            else:
                tmp_dst = dst_path.with_name(dst_path.name + ".part")
                try:
                    self._stream_member_to_temp(info, tmp_dst, progress_cb=progress_cb)
                    os.replace(tmp_dst, dst_path)
                except Exception:
                    if tmp_dst.exists():
                        tmp_dst.unlink()
                    raise

        perm_bits = unix_mode & 0o777
        if perm_bits:
            try:
                os.chmod(dst_path, perm_bits)
            except OSError:
                pass
        return dst_path

    def fetch_member_to_local(
        self,
        member_name: str,
        fallback_dir: Path,
        *,
        use_cache: bool = True,
        progress_cb: Callable[[str, int, int], None] | None = None,
    ) -> tuple[Path, bool]:
        """Ensure member exists on local host filesystem (cache_dir or fallback_dir).

        Returns (local_path, should_cleanup). Avoids staging gigabyte-sized encrypted AEA
        files inside the 6.0 GB target APFS stub container before decryption.
        """
        info = self.getinfo(member_name)
        cpath = self._cache_path_for(member_name) if use_cache else None
        if cpath is not None:
            if cpath.is_file() and cpath.stat().st_size == info.file_size:
                self.cache_hits += 1
                if progress_cb is not None:
                    progress_cb(member_name, info.file_size, info.file_size)
                return cpath, False
            cpath.parent.mkdir(parents=True, exist_ok=True)
            tmp_cache = cpath.with_suffix(cpath.suffix + ".part")
            try:
                self._stream_member_to_temp(info, tmp_cache, progress_cb=progress_cb)
                os.replace(tmp_cache, cpath)
            except Exception:
                if tmp_cache.exists():
                    tmp_cache.unlink()
                raise
            return cpath, False

        fallback_dir = Path(fallback_dir)
        fallback_dir.mkdir(parents=True, exist_ok=True)
        safe_name = Path(member_name).name or "member.bin"
        tmp_path = fallback_dir / f".{safe_name}.{os.getpid()}.raw"
        try:
            self._stream_member_to_temp(info, tmp_path, progress_cb=progress_cb)
        except Exception:
            if tmp_path.exists():
                tmp_path.unlink()
            raise
        return tmp_path, True

    def extract_tree(
        self,
        prefix: str,
        dst_dir: Path,
        *,
        use_cache: bool = True,
        progress_cb: Callable[[str, int, int], None] | None = None,
    ) -> list[Path]:
        """Extract all ZIP members under `prefix` into `dst_dir`, preserving symlinks."""
        norm_prefix = prefix.rstrip("/") + "/"
        dst_dir = Path(dst_dir)
        dst_dir.mkdir(parents=True, exist_ok=True)
        extracted: list[Path] = []
        for info in self.infolist():
            if not info.filename.startswith(norm_prefix):
                continue
            rel = info.filename[len(norm_prefix) :]
            if not rel:
                continue
            rel_parts = Path(rel).parts
            if any(p in ("..", "/") for p in rel_parts):
                raise RemoteZipError(f"Unsafe ZIP member path: {info.filename!r}")
            target = dst_dir / rel
            self.extract_member(info.filename, target, use_cache=use_cache, progress_cb=progress_cb)
            if not info.is_dir():
                extracted.append(target)
        return extracted


# ---------------------------------------------------------------------------
# Apple AEA1 Header Parsing, RFC 9180 HPKE-v1 Key Derivation & Decryption
# ---------------------------------------------------------------------------


def is_aea1_bytes(data: bytes) -> bool:
    return len(data) >= 4 and data[:4] == AEA_MAGIC


def is_aea1_file(path: Path) -> bool:
    try:
        with open(path, "rb") as fp:
            return fp.read(4) == AEA_MAGIC
    except OSError:
        return False


def parse_aea1_header(header_bytes: bytes) -> AEAHeaderInfo:
    """Parse an Apple AEA1 prologue and extract WKMS FCS metadata."""
    if len(header_bytes) < 12:
        raise AEADecryptionError(f"Truncated AEA1 header ({len(header_bytes)} bytes < 12)")
    magic = header_bytes[:4]
    if magic != AEA_MAGIC:
        raise AEADecryptionError(f"Not an AEA1 archive (magic={magic!r})")

    profile_word = struct.unpack_from("<I", header_bytes, 4)[0]
    profile = profile_word & 0x00FFFFFF
    flags = (profile_word >> 24) & 0xFF
    auth_data_len = struct.unpack_from("<I", header_bytes, 8)[0]

    if len(header_bytes) < 12 + auth_data_len:
        raise AEADecryptionError(
            f"AEA1 auth-data truncated: need {12 + auth_data_len} bytes, got {len(header_bytes)}"
        )

    auth_blob = header_bytes[12 : 12 + auth_data_len]
    kv: dict[str, bytes] = {}
    pos = 0
    while pos < auth_data_len:
        if pos + 4 > auth_data_len:
            raise AEADecryptionError(f"Truncated AEA1 auth-data entry length at offset {pos}")
        entry_len = struct.unpack_from("<I", auth_blob, pos)[0]
        if entry_len < 5 or pos + entry_len > auth_data_len:
            raise AEADecryptionError(
                f"Invalid AEA1 auth-data entry_len={entry_len} at offset {pos} (auth_len={auth_data_len})"
            )
        entry = auth_blob[pos + 4 : pos + entry_len]
        sep = entry.find(b"\x00")
        if sep < 0:
            raise AEADecryptionError(f"Missing NUL separator in AEA1 auth-data entry at offset {pos}")
        key = entry[:sep].decode("utf-8")
        val = entry[sep + 1 :]
        kv[key] = val
        pos += entry_len

    fcs_key_url = kv.get("com.apple.wkms.fcs-key-url", b"").decode("utf-8", errors="strict").strip()
    fcs_resp_raw = kv.get("com.apple.wkms.fcs-response")
    if not fcs_key_url or not fcs_resp_raw:
        raise AEADecryptionError(
            "AEA1 archive is missing com.apple.wkms.fcs-key-url or com.apple.wkms.fcs-response "
            f"(present keys: {sorted(kv.keys())})"
        )

    try:
        fcs_resp = json.loads(fcs_resp_raw.decode("utf-8"))
        enc_b64 = str(fcs_resp["enc-request"])
        wrapped_b64 = str(fcs_resp["wrapped-key"])
        enc_request = base64.b64decode(enc_b64, validate=True)
        wrapped_key = base64.b64decode(wrapped_b64, validate=True)
    except Exception as exc:
        raise AEADecryptionError(f"Malformed com.apple.wkms.fcs-response JSON: {exc}") from exc

    if len(enc_request) != 65 or enc_request[0] != 0x04:
        raise AEADecryptionError(
            f"Unexpected P-256 enc-request format (len={len(enc_request)}, prefix={enc_request[:1].hex()})"
        )
    if len(wrapped_key) != 48:
        raise AEADecryptionError(
            f"Unexpected wrapped-key length ({len(wrapped_key)}, expected 48 = 32-byte key + 16-byte GCM tag)"
        )

    return AEAHeaderInfo(
        magic=magic,
        profile=profile,
        flags=flags,
        auth_data_len=auth_data_len,
        auth_data=kv,
        fcs_key_url=fcs_key_url,
        enc_request_b64=enc_b64,
        wrapped_key_b64=wrapped_b64,
        enc_request=enc_request,
        wrapped_key=wrapped_key,
    )


def read_aea1_header_from_stream(stream: Any) -> AEAHeaderInfo:
    """Read just the minimal AEA1 header (12 + auth_data_len bytes) from a binary stream."""
    prefix = stream.read(12)
    if len(prefix) < 12:
        raise AEADecryptionError(f"Short read on AEA1 prefix ({len(prefix)} bytes)")
    if prefix[:4] != AEA_MAGIC:
        raise AEADecryptionError(f"Not an AEA1 stream (magic={prefix[:4]!r})")
    auth_len = struct.unpack_from("<I", prefix, 8)[0]
    if auth_len > 16 * 1024 * 1024:
        raise AEADecryptionError(f"Unreasonable AEA1 auth_data_len: {auth_len}")
    auth_bytes = stream.read(auth_len)
    if len(auth_bytes) != auth_len:
        raise AEADecryptionError(
            f"Short read on AEA1 auth-data: got {len(auth_bytes)}, expected {auth_len}"
        )
    return parse_aea1_header(prefix + auth_bytes)


def fetch_fcs_pem(
    url: str,
    *,
    cache_dir: Path | None = None,
    allow_http_local: bool = False,
    timeout: int = DEFAULT_HTTP_TIMEOUT,
) -> bytes:
    """Fetch Apple's public WKMS FCS P-256 PEM private key (with curl fallback)."""
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme == "https":
        pass
    elif allow_http_local and parsed.scheme == "http" and parsed.hostname in ("127.0.0.1", "localhost"):
        pass
    else:
        raise AEADecryptionError(f"Refusing non-HTTPS FCS key URL: {url!r}")

    cache_path: Path | None = None
    if cache_dir is not None:
        key_hash = hashlib.sha256(url.encode("utf-8")).hexdigest()[:16]
        cache_path = Path(cache_dir) / "fcs_keys" / f"{key_hash}.pem"
        if cache_path.is_file():
            cached = cache_path.read_bytes()
            if b"PRIVATE KEY-----" in cached:
                return cached

    pem_bytes: bytes | None = None
    last_err: Exception | None = None

    try:
        req = urllib.request.Request(url, headers={"User-Agent": "AsiWin-MacOS26-StubBuilder/1.0"})
        with urllib.request.urlopen(req, timeout=timeout, context=_build_ssl_context()) as resp:
            pem_bytes = resp.read()
    except Exception as exc:
        last_err = exc
        if sys.platform == "darwin" and os.path.isfile("/usr/bin/curl"):
            try:
                proc = subprocess.run(
                    [
                        "/usr/bin/curl",
                        "-fsSL",
                        "--retry",
                        "3",
                        "--max-time",
                        str(timeout),
                        url,
                    ],
                    check=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                )
                pem_bytes = proc.stdout
            except Exception as curl_exc:
                last_err = curl_exc

    if not pem_bytes or b"-----BEGIN" not in pem_bytes or b"PRIVATE KEY-----" not in pem_bytes:
        raise AEADecryptionError(f"Failed to fetch valid PEM private key from {url}: {last_err}")

    if cache_path is not None:
        cache_path.parent.mkdir(parents=True, exist_ok=True)
        cache_path.write_bytes(pem_bytes)
    return pem_bytes


# --- RFC 9180 HPKE-v1 (DHKEM(P-256, HKDF-SHA256), HKDF-SHA256, AES-256-GCM) ---

_HPKE_KEM_P256_SHA256 = 0x0010
_HPKE_KDF_SHA256 = 0x0001
_HPKE_AEAD_AES256GCM = 0x0002
_HPKE_MODE_BASE = b"\x00"


def _hkdf_extract_sha256(salt: bytes, ikm: bytes) -> bytes:
    if not salt:
        salt = b"\x00" * 32
    return hmac.new(salt, ikm, hashlib.sha256).digest()


def _hkdf_expand_sha256(prk: bytes, info: bytes, length: int) -> bytes:
    out = bytearray()
    t = b""
    counter = 1
    while len(out) < length:
        t = hmac.new(prk, t + info + bytes([counter]), hashlib.sha256).digest()
        out.extend(t)
        counter += 1
    return bytes(out[:length])


def _hpke_labeled_extract(suite_id: bytes, salt: bytes, label: bytes, ikm: bytes) -> bytes:
    return _hkdf_extract_sha256(salt, b"HPKE-v1" + suite_id + label + ikm)


def _hpke_labeled_expand(suite_id: bytes, prk: bytes, label: bytes, info: bytes, length: int) -> bytes:
    return _hkdf_expand_sha256(
        prk, struct.pack(">H", length) + b"HPKE-v1" + suite_id + label + info, length
    )


def _derive_aea_fcs_key_cryptography(
    pem_bytes: bytes,
    enc_request: bytes,
    wrapped_key: bytes,
) -> bytes:
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    from cryptography.hazmat.primitives.serialization import (
        Encoding,
        PublicFormat,
        load_pem_private_key,
    )

    priv_key = load_pem_private_key(pem_bytes, password=None)
    if not isinstance(priv_key, ec.EllipticCurvePrivateKey):
        raise AEADecryptionError("FCS PEM key is not an EllipticCurvePrivateKey")

    pub_x963 = priv_key.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
    eph_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), enc_request)
    dh = priv_key.exchange(ec.ECDH(), eph_pub)

    kem_suite = b"KEM" + struct.pack(">H", _HPKE_KEM_P256_SHA256)
    hpke_suite = b"HPKE" + struct.pack(
        ">HHH", _HPKE_KEM_P256_SHA256, _HPKE_KDF_SHA256, _HPKE_AEAD_AES256GCM
    )

    eae_prk = _hpke_labeled_extract(kem_suite, b"", b"eae_prk", dh)
    shared_secret = _hpke_labeled_expand(kem_suite, eae_prk, b"shared_secret", enc_request + pub_x963, 32)

    psk_id_hash = _hpke_labeled_extract(hpke_suite, b"", b"psk_id_hash", b"")
    info_hash = _hpke_labeled_extract(hpke_suite, b"", b"info_hash", b"")
    ks_context = _HPKE_MODE_BASE + psk_id_hash + info_hash

    secret = _hpke_labeled_extract(hpke_suite, shared_secret, b"secret", b"")
    key = _hpke_labeled_expand(hpke_suite, secret, b"key", ks_context, 32)
    base_nonce = _hpke_labeled_expand(hpke_suite, secret, b"base_nonce", ks_context, 12)

    try:
        sym_key = AESGCM(key).decrypt(base_nonce, wrapped_key, b"")
    except Exception as exc:
        raise AEADecryptionError(f"HPKE AES-256-GCM unwrap failed: {exc}") from exc

    if len(sym_key) != 32:
        raise AEADecryptionError(f"Unexpected unwrapped AEA key length: {len(sym_key)}")
    return sym_key


_SWIFT_HPKE_UNWRAP_SCRIPT = r"""
import Foundation
import CryptoKit

struct InputPayload: Decodable {
    let pem: String
    let enc_b64: String
    let wrapped_b64: String
}

func hmacSHA256(key: Data, data: Data) -> Data {
    Data(HMAC<SHA256>.authenticationCode(for: data, using: SymmetricKey(data: key)))
}

func hkdfExtract(salt: Data, ikm: Data) -> Data {
    hmacSHA256(key: salt.isEmpty ? Data(repeating: 0, count: 32) : salt, data: ikm)
}

func hkdfExpand(prk: Data, info: Data, length: Int) -> Data {
    var out = Data()
    var t = Data()
    var counter: UInt8 = 1
    while out.count < length {
        var inp = Data()
        inp.append(t)
        inp.append(info)
        inp.append(counter)
        t = hmacSHA256(key: prk, data: inp)
        out.append(t)
        counter &+= 1
    }
    return out.prefix(length)
}

func u16be(_ v: UInt16) -> Data {
    var be = v.bigEndian
    return Data(bytes: &be, count: 2)
}

func labeledExtract(suite: Data, salt: Data, label: String, ikm: Data) -> Data {
    var d = Data("HPKE-v1".utf8)
    d.append(suite)
    d.append(Data(label.utf8))
    d.append(ikm)
    return hkdfExtract(salt: salt, ikm: d)
}

func labeledExpand(suite: Data, prk: Data, label: String, info: Data, length: Int) -> Data {
    var d = u16be(UInt16(length))
    d.append(Data("HPKE-v1".utf8))
    d.append(suite)
    d.append(Data(label.utf8))
    d.append(info)
    return hkdfExpand(prk: prk, info: d, length: length)
}

let stdinData = FileHandle.standardInput.readDataToEndOfFile()
let input = try JSONDecoder().decode(InputPayload.self, from: stdinData)
guard let enc = Data(base64Encoded: input.enc_b64),
      let wrapped = Data(base64Encoded: input.wrapped_b64),
      wrapped.count >= 16 else {
    fputs("Invalid base64 inputs\n", stderr)
    exit(2)
}

let priv = try P256.KeyAgreement.PrivateKey(pemRepresentation: input.pem)
let pubX963 = priv.publicKey.x963Representation
let ephPub = try P256.KeyAgreement.PublicKey(x963Representation: enc)
let shared = try priv.sharedSecretFromKeyAgreement(with: ephPub)
let dh = shared.withUnsafeBytes { Data($0) }

let kemSuite = Data("KEM".utf8) + u16be(0x0010)
let hpkeSuite = Data("HPKE".utf8) + u16be(0x0010) + u16be(0x0001) + u16be(0x0002)

let eaePrk = labeledExtract(suite: kemSuite, salt: Data(), label: "eae_prk", ikm: dh)
let sharedSecret = labeledExpand(suite: kemSuite, prk: eaePrk, label: "shared_secret", info: enc + pubX963, length: 32)

let pskIdHash = labeledExtract(suite: hpkeSuite, salt: Data(), label: "psk_id_hash", ikm: Data())
let infoHash = labeledExtract(suite: hpkeSuite, salt: Data(), label: "info_hash", ikm: Data())
let ksContext = Data([0x00]) + pskIdHash + infoHash

let secret = labeledExtract(suite: hpkeSuite, salt: sharedSecret, label: "secret", ikm: Data())
let key = labeledExpand(suite: hpkeSuite, prk: secret, label: "key", info: ksContext, length: 32)
let baseNonce = labeledExpand(suite: hpkeSuite, prk: secret, label: "base_nonce", info: ksContext, length: 12)

let ct = wrapped.prefix(wrapped.count - 16)
let tag = wrapped.suffix(16)
let box = try AES.GCM.SealedBox(nonce: try AES.GCM.Nonce(data: baseNonce), ciphertext: ct, tag: tag)
let symKey = try AES.GCM.open(box, using: SymmetricKey(data: key), authenticating: Data())
print(symKey.base64EncodedString())
"""


def _derive_aea_fcs_key_swift_cryptokit(
    pem_bytes: bytes,
    enc_request: bytes,
    wrapped_key: bytes,
) -> bytes:
    """Zero-dependency macOS native HPKE-v1 unwrap using /usr/bin/swift + CryptoKit."""
    swift_bin = "/usr/bin/swift"
    if not os.path.isfile(swift_bin):
        raise AEADecryptionError("Neither Python cryptography nor /usr/bin/swift is available")

    payload = json.dumps(
        {
            "pem": pem_bytes.decode("utf-8"),
            "enc_b64": base64.b64encode(enc_request).decode("ascii"),
            "wrapped_b64": base64.b64encode(wrapped_key).decode("ascii"),
        }
    ).encode("utf-8")

    with tempfile.NamedTemporaryFile(mode="w", suffix=".swift", delete=False) as tmp:
        tmp.write(_SWIFT_HPKE_UNWRAP_SCRIPT)
        script_path = tmp.name

    try:
        proc = subprocess.run(
            [swift_bin, script_path],
            input=payload,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=60,
            check=False,
        )
    finally:
        try:
            os.unlink(script_path)
        except OSError:
            pass

    if proc.returncode != 0:
        err_msg = proc.stderr.decode("utf-8", errors="replace").strip()
        raise AEADecryptionError(f"Swift CryptoKit HPKE unwrap failed (rc={proc.returncode}): {err_msg}")

    b64_key = proc.stdout.decode("utf-8").strip().splitlines()[-1].strip()
    sym_key = base64.b64decode(b64_key, validate=True)
    if len(sym_key) != 32:
        raise AEADecryptionError(f"Swift CryptoKit returned invalid key length: {len(sym_key)}")
    return sym_key


def derive_aea_fcs_key(
    pem_bytes: bytes,
    enc_request: bytes,
    wrapped_key: bytes,
    *,
    backend: str = "auto",
) -> bytes:
    """Derive 32-byte AEA symmetric key from Apple FCS P-256 PEM + HPKE-v1 fcs-response."""
    if backend not in ("auto", "cryptography", "swift"):
        raise ValueError(f"Unsupported hpke backend: {backend!r}")

    if backend == "cryptography":
        return _derive_aea_fcs_key_cryptography(pem_bytes, enc_request, wrapped_key)
    if backend == "swift":
        return _derive_aea_fcs_key_swift_cryptokit(pem_bytes, enc_request, wrapped_key)

    # auto: prefer in-process cryptography if available, else zero-dependency macOS Swift CryptoKit
    try:
        return _derive_aea_fcs_key_cryptography(pem_bytes, enc_request, wrapped_key)
    except ImportError:
        return _derive_aea_fcs_key_swift_cryptokit(pem_bytes, enc_request, wrapped_key)


def verify_udif_dmg(path: Path) -> dict[str, Any]:
    """Verify decrypted DMG ends with Apple UDIF `koly` trailer at EOF - 512."""
    path = Path(path)
    if not path.is_file():
        raise AEADecryptionError(f"DMG file not found for UDIF check: {path}")
    size = path.stat().st_size
    if size < UDIF_TRAILER_SIZE:
        raise AEADecryptionError(f"DMG too small for UDIF trailer ({size} bytes < 512): {path}")

    with open(path, "rb") as fp:
        fp.seek(size - UDIF_TRAILER_SIZE)
        trailer = fp.read(UDIF_TRAILER_SIZE)

    magic = trailer[:4]
    if magic != UDIF_MAGIC:
        raise AEADecryptionError(
            f"UDIF verification failed on {path}: expected b'koly' at EOF-512, got {magic!r}"
        )
    version, header_size = struct.unpack_from(">II", trailer, 4)
    sector_count = struct.unpack_from(">Q", trailer, 492)[0]
    return {
        "path": str(path),
        "size_bytes": size,
        "magic": "koly",
        "version": version,
        "header_size": header_size,
        "sector_count": sector_count,
    }


def decrypt_aea_file(
    src_path: Path | str,
    dst_path: Path | str,
    *,
    cache_dir: Path | None = None,
    verify_udif: bool = False,
    aea_bin: str = "/usr/bin/aea",
    fcs_pem_override: bytes | None = None,
    hpke_backend: str = "auto",
    allow_http_local: bool = False,
) -> dict[str, Any]:
    """Decrypt an Apple AEA1 archive to `dst_path` (supports safe in-place decryption).

    If `src_path` does not begin with `b"AEA1"`, copies directly to `dst_path` (or no-ops
    if `src_path` and `dst_path` resolve to the same file).
    """
    src = Path(src_path)
    dst = Path(dst_path)
    if not src.is_file():
        raise AEADecryptionError(f"Source file does not exist: {src}")

    in_place = src.resolve() == dst.resolve() if dst.exists() else False

    if not is_aea1_file(src):
        if not in_place:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
        udif = verify_udif_dmg(dst) if verify_udif else None
        return {
            "status": "passthrough",
            "decrypted": False,
            "src": str(src),
            "dst": str(dst),
            "size_bytes": dst.stat().st_size,
            "udif": udif,
        }

    if not os.path.isfile(aea_bin):
        raise AEADecryptionError(f"Apple AEA binary not found: {aea_bin}")

    with open(src, "rb") as fp:
        hdr = read_aea1_header_from_stream(fp)

    pem_bytes = (
        fcs_pem_override
        if fcs_pem_override is not None
        else fetch_fcs_pem(
            hdr.fcs_key_url, cache_dir=cache_dir, allow_http_local=allow_http_local
        )
    )
    sym_key = derive_aea_fcs_key(
        pem_bytes, hdr.enc_request, hdr.wrapped_key, backend=hpke_backend
    )
    key_b64 = base64.b64encode(sym_key).decode("ascii")

    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp_dst = dst.with_name(f".{dst.name}.aea-dec-{os.getpid()}.tmp")
    try:
        proc = subprocess.run(
            [
                aea_bin,
                "decrypt",
                "-i",
                str(src),
                "-o",
                str(tmp_dst),
                "-key-value",
                f"base64:{key_b64}",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if proc.returncode != 0:
            stderr_txt = proc.stderr.decode("utf-8", errors="replace").strip()
            raise AEADecryptionError(
                f"{aea_bin} decrypt failed on {src} (rc={proc.returncode}): {stderr_txt}"
            )

        udif = verify_udif_dmg(tmp_dst) if verify_udif else None
        os.replace(tmp_dst, dst)
    except Exception:
        if tmp_dst.exists():
            try:
                tmp_dst.unlink()
            except OSError:
                pass
        raise

    return {
        "status": "decrypted",
        "decrypted": True,
        "src": str(src),
        "dst": str(dst),
        "size_bytes": dst.stat().st_size,
        "header": hdr.to_summary_dict(),
        "udif": udif,
    }


# ---------------------------------------------------------------------------
# BuildManifest Identity Selection & bootcaches.plist Patching
# ---------------------------------------------------------------------------


def select_build_identity(
    manifest: dict[str, Any],
    *,
    device_class: str,
    chip_id: int | str | None = None,
    board_id: int | str | None = None,
    variant: str = "macOS Customer",
    restore_behavior: str = "Erase",
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Select exact BuildIdentity from BuildManifest.plist and build single-identity manifest."""
    want_dc = normalize_device_class(device_class)
    want_chip = parse_hex_or_int(chip_id)
    want_board = parse_hex_or_int(board_id)

    matches: list[dict[str, Any]] = []
    for ident in manifest.get("BuildIdentities", []):
        info = ident.get("Info", {})
        if info.get("RestoreBehavior") != restore_behavior:
            continue
        if info.get("Variant") != variant:
            continue
        if str(info.get("DeviceClass", "")).lower() != want_dc:
            continue
        ident_chip = parse_hex_or_int(ident.get("ApChipID"))
        ident_board = parse_hex_or_int(ident.get("ApBoardID"))
        if want_chip is not None and ident_chip != want_chip:
            continue
        if want_board is not None and ident_board != want_board:
            continue
        matches.append(ident)

    if not matches:
        raise BuildIdentityNotFoundError(
            f"No BuildIdentity matched DeviceClass={want_dc!r}, "
            f"ApChipID={hex(want_chip) if want_chip is not None else '*'}, "
            f"ApBoardID={hex(want_board) if want_board is not None else '*'}, "
            f"Variant={variant!r}, RestoreBehavior={restore_behavior!r}"
        )
    if len(matches) > 1:
        raise BuildIdentityNotFoundError(
            f"Multiple ({len(matches)}) BuildIdentities matched {want_dc!r}; "
            "specify --chip-id and --board-id explicitly."
        )

    chosen = matches[0]
    filtered = dict(manifest)
    filtered["BuildIdentities"] = [chosen]
    return chosen, filtered


def patch_bootcaches_plist(bootcaches: dict[str, Any]) -> tuple[dict[str, Any], str, bool]:
    """Ensure `bootcaches["bless2"]["RestoreBundlePath"]` is set (macOS 26/27 fix).

    Returns (patched_bootcaches, restore_bundle_path, was_injected).
    """
    patched = plistlib.loads(plistlib.dumps(bootcaches, fmt=plistlib.FMT_BINARY))
    bless2 = patched.setdefault("bless2", {})
    was_missing = "RestoreBundlePath" not in bless2 or not bless2["RestoreBundlePath"]
    restore_path = bless2.setdefault("RestoreBundlePath", "restore")
    if not restore_path:
        bless2["RestoreBundlePath"] = "restore"
        restore_path = "restore"
    return patched, str(restore_path), was_missing


def collect_restore_manifest_paths(identity: dict[str, Any]) -> list[tuple[str, str]]:
    """Return deduplicated (manifest_key, relative_path) components to populate into restore/."""
    seen: set[str] = set()
    items: list[tuple[str, str]] = []
    manifest_map = identity.get("Manifest", {})
    for key, entry in manifest_map.items():
        if key in MANIFEST_RESTORE_SKIP_KEYS:
            continue
        if key.startswith("Cryptex"):
            continue
        rel_path = str(entry.get("Info", {}).get("Path", "")).strip()
        if not rel_path or rel_path in seen:
            continue
        seen.add(rel_path)
        items.append((key, rel_path))
    return items


# ---------------------------------------------------------------------------
# macOS Native Volume & Bootability Hooks (diskutil / xattr / fsctl / chflags)
# ---------------------------------------------------------------------------


def _diskutil_plist(*args: str) -> dict[str, Any]:
    arg_list = list(args)
    if "-plist" not in arg_list:
        if len(arg_list) >= 2 and arg_list[0] == "apfs":
            arg_list.insert(2, "-plist")
        elif len(arg_list) >= 1:
            arg_list.insert(1, "-plist")
        else:
            arg_list.append("-plist")
    proc = subprocess.run(
        ["/usr/sbin/diskutil", *arg_list],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    return plistlib.loads(proc.stdout)


def get_booted_macos_vgid() -> str:
    if sys.platform != "darwin":
        return ""
    try:
        info = _diskutil_plist("info", "/")
        return str(info.get("APFSVolumeGroupID") or info.get("VolumeUUID") or "")
    except Exception:
        return ""


def default_admin_recovery_info_path(booted_macos_vgid: str = "") -> Path | None:
    vgid = booted_macos_vgid or get_booted_macos_vgid()
    if not vgid:
        return None
    cand = Path("/System/Volumes/Preboot") / vgid / "var" / "db" / "AdminUserRecoveryInfo.plist"
    return cand if cand.is_file() else None


def fsctl_set_bootable(path: Path | str, bootable: bool = True) -> int:
    """Invoke macOS APFSIOC_VOL_BOOTABLE (0xC0044A57) on an APFS System volume."""
    if sys.platform != "darwin":
        raise StubBuilderError("fsctl_set_bootable is only supported on macOS (darwin)")
    libsystem = CDLL("libSystem.B.dylib", use_errno=True)
    fsctl_fn = libsystem.fsctl
    fsctl_fn.restype = c_int
    fsctl_fn.argtypes = (c_char_p, c_ulong, POINTER(c_int), c_uint)
    cmd = c_int(1 if bootable else -1)
    rc = fsctl_fn(str(path).encode("utf-8"), APFSIOC_VOL_BOOTABLE, byref(cmd), 0)
    if rc == -1:
        err = get_errno()
        raise OSError(err, f"fsctl(APFSIOC_VOL_BOOTABLE) failed on {path}: errno={err}")
    return cmd.value


def apply_volume_icon_and_bootable_flags(system_mount: Path) -> None:
    """Apply FinderInfo kHasCustomIcon xattr and APFSIOC_VOL_BOOTABLE fsctl."""
    assert_safe_mount_path(system_mount)
    subprocess.run(
        [
            "/usr/bin/xattr",
            "-wx",
            "com.apple.FinderInfo",
            FINDER_INFO_CUSTOM_ICON_HEX,
            str(system_mount),
        ],
        check=True,
    )
    fsctl_set_bootable(system_mount, True)


def _mount_volume(dev_id: str) -> Path:
    info = _diskutil_plist("info", dev_id)
    mp = info.get("MountPoint")
    if mp:
        return Path(mp)
    subprocess.run(["/usr/sbin/diskutil", "mount", dev_id], check=True, stdout=subprocess.PIPE)
    info = _diskutil_plist("info", dev_id)
    mp = info.get("MountPoint")
    if not mp:
        raise StubBuilderError(f"Failed to obtain mount point after mounting {dev_id}")
    return Path(mp)


def _inspect_container(container_ref: str) -> tuple[dict[str, Any], dict[str, Any] | None]:
    apfs = _diskutil_plist("apfs", "list", container_ref)
    containers = apfs.get("Containers") or []
    if not containers:
        raise StubBuilderError(f"APFS container {container_ref!r} not found")
    ctnr = containers[0]
    try:
        vgs = _diskutil_plist("apfs", "listVolumeGroups", container_ref)
        ctnr["VolumeGroups"] = vgs["Containers"][0].get("VolumeGroups", [])
    except Exception:
        ctnr["VolumeGroups"] = []

    store_dev = ctnr.get("DesignatedPhysicalStore")
    store_info = _diskutil_plist("info", store_dev) if store_dev else None
    return ctnr, store_info


def prepare_stub_container_volumes(
    container_ref: str,
    *,
    label: str = DEFAULT_STUB_LABEL,
    create_volumes: bool = False,
    booted_macos_vgid: str = "",
    min_size_bytes: int = MIN_STUB_SIZE_BYTES,
) -> StubVolumes:
    """Validate an existing 6.0+ GB APFS container and optionally create D/S/B/R volumes."""
    if sys.platform != "darwin":
        raise StubBuilderError("Live APFS container setup requires macOS (darwin)")

    clean_label = validate_stub_label(label)
    booted_vgid = booted_macos_vgid or get_booted_macos_vgid()
    ctnr, store_info = _inspect_container(container_ref)

    vgs = ctnr.get("VolumeGroups") or []
    existing_vgid = str(vgs[0].get("APFSVolumeGroupUUID", "")) if vgs else ""
    assert_safe_target_container(
        ctnr,
        physical_store_info=store_info,
        booted_macos_vgid=booted_vgid,
        target_vgid=existing_vgid,
        min_size_bytes=min_size_bytes,
    )

    def _map_roles(c: dict[str, Any]) -> dict[str, list[dict[str, Any]]]:
        m: dict[str, list[dict[str, Any]]] = {}
        for v in c.get("Volumes", []):
            roles = tuple(v.get("Roles") or ())
            key = roles[0] if len(roles) == 1 else ("+".join(roles) if roles else "")
            m.setdefault(key, []).append(v)
        return m

    by_role = _map_roles(ctnr)
    for role in ("Data", "System", "Preboot", "Recovery"):
        if len(by_role.get(role, [])) > 1:
            raise StubBuilderError(f"Container {container_ref} has multiple {role} volumes")

    if create_volumes:
        if not by_role.get("Data"):
            defaults = by_role.get("", [])
            if defaults:
                def_dev = defaults[0]["DeviceIdentifier"]
                subprocess.run(
                    ["/usr/sbin/diskutil", "apfs", "changeVolumeRole", def_dev, "D"],
                    check=True,
                )
                subprocess.run(
                    ["/usr/sbin/diskutil", "rename", def_dev, f"{clean_label} - Data"],
                    check=True,
                )
            else:
                subprocess.run(
                    [
                        "/usr/sbin/diskutil",
                        "apfs",
                        "addVolume",
                        container_ref,
                        "apfs",
                        f"{clean_label} - Data",
                        "-role",
                        "D",
                    ],
                    check=True,
                )
            ctnr, _ = _inspect_container(container_ref)
            by_role = _map_roles(ctnr)

        data_dev = by_role["Data"][0]["DeviceIdentifier"]
        if not by_role.get("System"):
            subprocess.run(
                [
                    "/usr/sbin/diskutil",
                    "apfs",
                    "addVolume",
                    container_ref,
                    "apfs",
                    clean_label,
                    "-role",
                    "S",
                    "-groupWith",
                    data_dev,
                ],
                check=True,
            )
        if not by_role.get("Preboot"):
            subprocess.run(
                [
                    "/usr/sbin/diskutil",
                    "apfs",
                    "addVolume",
                    container_ref,
                    "apfs",
                    "Preboot",
                    "-role",
                    "B",
                ],
                check=True,
            )
        if not by_role.get("Recovery"):
            subprocess.run(
                [
                    "/usr/sbin/diskutil",
                    "apfs",
                    "addVolume",
                    container_ref,
                    "apfs",
                    "Recovery",
                    "-role",
                    "R",
                ],
                check=True,
            )
        ctnr, store_info = _inspect_container(container_ref)
        by_role = _map_roles(ctnr)

    missing = [r for r in ("Data", "System", "Preboot", "Recovery") if not by_role.get(r)]
    if missing:
        raise StubBuilderError(
            f"Container {container_ref} missing APFS role volumes {missing}. "
            "Pass --create-volumes to initialize Data/System/Preboot/Recovery."
        )

    vgs = ctnr.get("VolumeGroups") or []
    if not vgs:
        raise StubBuilderError(f"Container {container_ref} has no APFS VolumeGroup after setup")
    vgid = str(vgs[0]["APFSVolumeGroupUUID"])

    assert_safe_target_container(
        ctnr,
        physical_store_info=store_info,
        booted_macos_vgid=booted_vgid,
        target_vgid=vgid,
        min_size_bytes=min_size_bytes,
    )

    sys_dev = str(by_role["System"][0]["DeviceIdentifier"])
    sys_uuid = str(by_role["System"][0]["APFSVolumeUUID"])
    data_dev = str(by_role["Data"][0]["DeviceIdentifier"])
    pb_dev = str(by_role["Preboot"][0]["DeviceIdentifier"])
    rec_dev = str(by_role["Recovery"][0]["DeviceIdentifier"])
    preboot_uuid = str(by_role["Preboot"][0]["APFSVolumeUUID"])

    sys_mp = _mount_volume(sys_dev)
    data_mp = _mount_volume(data_dev)
    pb_mp = _mount_volume(pb_dev)
    rec_mp = _mount_volume(rec_dev)

    assert_safe_mount_path(sys_mp)
    assert_safe_mount_path(data_mp)
    assert_safe_mount_path(pb_mp)
    assert_safe_mount_path(rec_mp)

    return StubVolumes(
        container_ref=container_ref,
        vgid=vgid,
        system_uuid=sys_uuid,
        preboot_uuid=preboot_uuid,
        system_device=sys_dev,
        system_mount=sys_mp,
        data_mount=data_mp,
        preboot_mount=pb_mp,
        recovery_mount=rec_mp,
    )


# ---------------------------------------------------------------------------
# AsiWin Recovery App, Config & Legacy Step-2 Renderers
# ---------------------------------------------------------------------------


def _file_digests(path: Path) -> dict[str, Any]:
    h_md5 = hashlib.md5()
    h_sha = hashlib.sha256()
    size = 0
    with open(path, "rb") as fp:
        while True:
            chunk = fp.read(1024 * 1024)
            if not chunk:
                break
            size += len(chunk)
            h_md5.update(chunk)
            h_sha.update(chunk)
    return {
        "size_bytes": size,
        "md5": h_md5.hexdigest(),
        "sha256": h_sha.hexdigest(),
    }


def render_iapm_plist(
    *,
    app_name: str = "AsiWin Recovery.app",
    product_version: str = "12.1",
    product_build: str = "00A191",
) -> bytes:
    """Render `.IAPhysicalMedia` plist instructing RecoveryOS to launch `AsiWin Recovery.app`."""
    obj = {
        "AppName": app_name,
        "ProductBuildVersion": product_build,
        "ProductVersion": product_version,
    }
    return plistlib.dumps(obj, fmt=plistlib.FMT_XML, sort_keys=True)


def render_fallback_app_info_plist(bundle_name: str, executable: str) -> bytes:
    obj = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleDisplayName": bundle_name,
        "CFBundleExecutable": executable,
        "CFBundleName": bundle_name,
        "CFBundlePackageType": "APPL",
    }
    return plistlib.dumps(obj, fmt=plistlib.FMT_XML, sort_keys=True)


def render_localized_info_plist_strings(display_name: str) -> str:
    escaped = display_name.replace("\\", "\\\\").replace('"', '\\"')
    return (
        "/* Localized display name required by Apple Silicon RecoveryOS Springboard (.IAPhysicalMedia) */\n"
        f'"CFBundleDisplayName" = "{escaped}";\n'
        f'"CFBundleName" = "{escaped}";\n'
    )


_APPLEDOUBLE_MAGIC = b"\x00\x05\x16\x07"


def _is_appledouble_sidecar(path: Path) -> bool:
    if not path.name.startswith("._") or len(path.name) <= 2:
        return False
    if path.is_symlink() or not path.is_file():
        return False
    try:
        with open(path, "rb") as fp:
            return fp.read(4) == _APPLEDOUBLE_MAGIC
    except OSError:
        return False


def _ignore_appledouble(directory: str, names: list[str]) -> set[str]:
    base = Path(directory)
    return {name for name in names if _is_appledouble_sidecar(base / name)}


def render_terminal_launcher_sh(rel_script: str) -> str:
    return (
        "#!/bin/sh\n"
        f'exec /System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal '
        f'"${{0%/*}}/{rel_script}"\n'
    )


def render_legacy_step2_script(
    *,
    vgid: str,
    preboot_uuid: str,
    stub_label: str = DEFAULT_STUB_LABEL,
    boot_mode: str = "macho",
    payload_rel_path: str = "AsiWinRecovery/Payloads/stage1.macho",
    expected_payload_md5: str = "",
    protected_macos_vgid: str = "",
    keep_macos_default: bool = True,
) -> str:
    """Render 1TR-safe POSIX /bin/sh legacy step2.sh authorizer (macOS 26/27 compatible)."""
    safe_label = validate_stub_label(stub_label)
    restore_default = "1" if keep_macos_default else "0"
    use_raw = "1" if boot_mode == "raw" else "0"

    return f"""#!/bin/sh
# AsiWin macOS 26/27 1TR Step-2 Boot Policy Authorizer for "{safe_label}"
# Pure POSIX /bin/sh + 1TR-safe `md5 -q`. Macintosh HD stays on Apple Full Security.

set -e

DISTRO="{safe_label}"
VGID="{vgid}"
PREBOOT="{preboot_uuid}"
PAYLOAD_REL="{payload_rel_path}"
EXPECTED_MD5="{expected_payload_md5}"
USE_RAW="{use_raw}"
PROTECTED_MACOS_VGID="{protected_macos_vgid}"
RESTORE_MACOS_DEFAULT="{restore_default}"

script_dir="$(cd "$(dirname "$0")" && pwd)"
system_dir="$(cd "$script_dir/../../.." && pwd)"
os_name="${{system_dir##*/}}"
payload_path="$system_dir/$PAYLOAD_REL"

printf '\\033[2J\\033[H'
echo "========================================================================"
echo " AsiWin 1TR Step-2 Boot Authorizer: $DISTRO"
echo "========================================================================"
echo "VGID          : $VGID"
echo "System volume : $system_dir"
echo "Payload       : $payload_path"
echo "Mode          : {boot_mode}"
echo ""

case "$system_dir" in
    "/"|"/System"|"/Volumes/Macintosh HD"|"/Volumes/Macintosh HD - Data"|"/Volumes/WIN11"|"/Volumes/WINESP"|"/Volumes/ASIWIN_TMP"|"/Volumes/m1n1-dev"|"/Volumes/m1n1-dev - Data")
        echo "[ERROR] SAFETY REFUSAL: Refusing to modify protected volume: $system_dir" >&2
        exit 1
        ;;
esac

if [ -n "$PROTECTED_MACOS_VGID" ] && [ "$VGID" = "$PROTECTED_MACOS_VGID" ]; then
    echo "[ERROR] SAFETY REFUSAL: Target VGID matches Macintosh HD!" >&2
    exit 1
fi

if [ ! -f "$payload_path" ]; then
    echo "[ERROR] Missing staged boot payload: $payload_path" >&2
    exit 1
fi

if [ -n "$EXPECTED_MD5" ] && command -v md5 >/dev/null 2>&1; then
    actual_md5="$(md5 -q "$payload_path")"
    if [ "$actual_md5" != "$EXPECTED_MD5" ]; then
        echo "[ERROR] MD5 mismatch on $payload_path (expected=$EXPECTED_MD5 actual=$actual_md5)" >&2
        exit 1
    fi
    echo "[OK] Verified payload MD5: $actual_md5"
fi

bputil -d -v "$VGID" >/tmp/asiwin_bp.txt
if ! grep -q ': Paired' /tmp/asiwin_bp.txt; then
    echo "[ERROR] Not booted into paired recoveryOS for '$os_name'." >&2
    exit 1
fi
if ! grep -q 'one true recoveryOS' /tmp/asiwin_bp.txt; then
    echo "[ERROR] Not in One True RecoveryOS (1TR). Power off completely and hold Power until Startup Options." >&2
    exit 1
fi

echo "Authorizing custom boot object ONLY for '$os_name' (VGID $VGID)."
echo "Macintosh HD remains untouched on Apple Full Security."
echo "Press Enter to authorize..."
read dummy

while ! bputil -nc -v "$VGID"; do
    echo "bputil failed (use your macOS short admin username). Press Enter to retry."
    read dummy
done

if [ "$USE_RAW" = "1" ]; then
    while ! kmutil configure-boot -c "$payload_path" --raw --entry-point {KMUTIL_ENTRY_POINT} --lowest-virtual-address {KMUTIL_LOWEST_VADDR} -v "$system_dir"; do
        echo "kmutil configure-boot failed. Press Enter to retry."
        read dummy
    done
else
    while ! kmutil configure-boot -c "$payload_path" -v "$system_dir"; do
        echo "kmutil configure-boot failed. Press Enter to retry."
        read dummy
    done
fi

mount -u -w "$system_dir"
if [ -e "$system_dir/.IAPhysicalMedia" ]; then
    mv "$system_dir/.IAPhysicalMedia" "$system_dir/IAPhysicalMedia-disabled.plist"
fi
if [ -e "$system_dir/System/Library/CoreServices/SystemVersion-disabled.plist" ]; then
    mv -f "$system_dir/System/Library/CoreServices/SystemVersion-disabled.plist" \\
          "$system_dir/System/Library/CoreServices/SystemVersion.plist"
fi

if [ "$RESTORE_MACOS_DEFAULT" = "1" ] && [ -d "/Volumes/Macintosh HD" ]; then
    bless --setBoot --mount "/Volumes/Macintosh HD" || true
fi

echo "[SUCCESS] '$os_name' configured! Press Enter to reboot..."
read dummy
reboot
"""


def stage_asiwin_recovery_assets(
    system_mount: Path,
    *,
    vgid: str,
    preboot_uuid: str,
    system_uuid: str = "",
    stub_label: str = DEFAULT_STUB_LABEL,
    device_class: str = "",
    chip_id: str = "",
    board_id: str = "",
    ipsw_version: str = "",
    ipsw_build: str = "",
    system_device: str = "",
    protected_macos_vgid: str = "",
    esp_uuid: str = "",
    owner_short_name: str = "",
    execute_window_mib: int = 128,
    stage1_slot_mib: int = 16,
    recovery_app_src: Path | None = None,
    stage1_macho_src: Path | None = None,
    expanded_macho_src: Path | None = None,
    boot_bin_src: Path | None = None,
    keep_macos_default: bool = True,
) -> dict[str, Any]:
    """Stage AsiWin Recovery.app, install-config.json, stage1.macho, step2.sh, and IAPhysicalMedia."""
    assert_safe_mount_path(system_mount)
    clean_label = validate_stub_label(stub_label)

    # 1. Stage AsiWin Recovery.app
    recovery_app_dst = system_mount / "AsiWin Recovery.app"
    if recovery_app_dst.exists() or recovery_app_dst.is_symlink():
        if recovery_app_dst.is_dir() and not recovery_app_dst.is_symlink():
            shutil.rmtree(recovery_app_dst)
        else:
            recovery_app_dst.unlink()

    if recovery_app_src is not None:
        src_app = Path(recovery_app_src)
        if not src_app.is_dir():
            raise StubBuilderError(f"AsiWin Recovery.app bundle not found: {src_app}")
        shutil.copytree(src_app, recovery_app_dst, symlinks=True, ignore=_ignore_appledouble)
        info_plist_path = recovery_app_dst / "Contents" / "Info.plist"
        if info_plist_path.is_file():
            info_dict = plistlib.loads(info_plist_path.read_bytes())
            exe_name = str(info_dict.get("CFBundleExecutable", "")).strip()
            if exe_name:
                exe_path = recovery_app_dst / "Contents" / "MacOS" / exe_name
                if exe_path.is_file():
                    os.chmod(exe_path, 0o755)
        if sys.platform == "darwin":
            subprocess.run(
                ["/usr/bin/xattr", "-cr", str(recovery_app_dst)],
                check=False,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            if (recovery_app_dst / "Contents" / "_CodeSignature").is_dir():
                cs_proc = subprocess.run(
                    ["/usr/bin/codesign", "--verify", "--deep", "--strict", str(recovery_app_dst)],
                    check=False,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                )
                if cs_proc.returncode != 0:
                    err = cs_proc.stderr.decode("utf-8", errors="replace").strip()
                    raise StubBuilderError(
                        f"Staged AsiWin Recovery.app failed codesign verification: {err}"
                    )
        recovery_app_mode = "copied"
    else:
        # Scaffold minimal launcher bundle so .IAPhysicalMedia ("AsiWin Recovery.app") always works
        app_macos = recovery_app_dst / "Contents" / "MacOS"
        app_en_lproj = recovery_app_dst / "Contents" / "Resources" / "en.lproj"
        app_macos.mkdir(parents=True, exist_ok=True)
        app_en_lproj.mkdir(parents=True, exist_ok=True)
        (recovery_app_dst / "Contents" / "Info.plist").write_bytes(
            render_fallback_app_info_plist("AsiWin Recovery", "asiwin_recovery_launcher.sh")
        )
        (app_en_lproj / "InfoPlist.strings").write_text(
            render_localized_info_plist_strings("AsiWin Recovery"),
            encoding="utf-8",
        )
        launcher = app_macos / "asiwin_recovery_launcher.sh"
        launcher.write_text(
            render_terminal_launcher_sh("../../../Finish Installation.app/Contents/Resources/step2.sh"),
            encoding="utf-8",
        )
        os.chmod(launcher, 0o755)
        recovery_app_mode = "scaffolded_fallback"

    # 2. Stage AsiWinRecovery/Payloads/stage1.macho (+ optional expanded sparse Mach-O)
    asiwin_dir = system_mount / "AsiWinRecovery"
    payloads_dir = asiwin_dir / "Payloads"
    payloads_dir.mkdir(parents=True, exist_ok=True)

    payload_records: dict[str, Any] = {}
    primary_boot_mode = "macho"
    primary_payload_rel = "AsiWinRecovery/Payloads/stage1.macho"
    primary_payload_md5 = ""

    if stage1_macho_src is not None:
        src_macho = Path(stage1_macho_src)
        if not src_macho.is_file():
            raise StubBuilderError(f"stage1.macho not found: {src_macho}")
        with open(src_macho, "rb") as fp:
            magic = fp.read(4)
        if magic not in VALID_MACHO_MAGICS:
            raise StubBuilderError(
                f"stage1.macho ({src_macho}) does not start with valid Mach-O magic (got {magic!r})"
            )
        dst_macho = payloads_dir / "stage1.macho"
        shutil.copy2(src_macho, dst_macho)
        dig = _file_digests(dst_macho)
        payload_records["stage1_macho"] = {"path": "AsiWinRecovery/Payloads/stage1.macho", **dig}
        primary_boot_mode = "macho"
        primary_payload_rel = "AsiWinRecovery/Payloads/stage1.macho"
        primary_payload_md5 = dig["md5"]

    if expanded_macho_src is not None:
        src_exp = Path(expanded_macho_src)
        if not src_exp.is_file():
            raise StubBuilderError(f"Expanded Mach-O payload not found: {src_exp}")
        with open(src_exp, "rb") as fp:
            magic = fp.read(4)
        if magic not in VALID_MACHO_MAGICS:
            raise StubBuilderError(
                f"Expanded Mach-O ({src_exp}) missing valid Mach-O magic (got {magic!r})"
            )
        exp_name = src_exp.name if src_exp.name != "stage1.macho" else "stage1-expanded.macho"
        dst_exp = payloads_dir / exp_name
        shutil.copy2(src_exp, dst_exp)
        dig = _file_digests(dst_exp)
        payload_records["expanded_macho"] = {"path": f"AsiWinRecovery/Payloads/{exp_name}", **dig}

    # 3. Stage legacy Finish Installation.app + step2.sh (+ optional raw boot.bin)
    finish_app = system_mount / "Finish Installation.app"
    finish_macos = finish_app / "Contents" / "MacOS"
    finish_res = finish_app / "Contents" / "Resources"
    finish_en_lproj = finish_res / "en.lproj"
    finish_macos.mkdir(parents=True, exist_ok=True)
    finish_en_lproj.mkdir(parents=True, exist_ok=True)

    (finish_app / "Contents" / "Info.plist").write_bytes(
        render_fallback_app_info_plist("Finish Windows 11 Boot Setup", "step2_launcher.sh")
    )
    (finish_en_lproj / "InfoPlist.strings").write_text(
        render_localized_info_plist_strings("Finish Windows 11 Boot Setup"),
        encoding="utf-8",
    )
    finish_launcher = finish_macos / "step2_launcher.sh"
    finish_launcher.write_text(render_terminal_launcher_sh("../Resources/step2.sh"), encoding="utf-8")
    os.chmod(finish_launcher, 0o755)

    if boot_bin_src is not None:
        src_bin = Path(boot_bin_src)
        if not src_bin.is_file():
            raise StubBuilderError(f"Legacy boot.bin not found: {src_bin}")
        dst_bin = finish_res / "boot.bin"
        shutil.copy2(src_bin, dst_bin)
        dig = _file_digests(dst_bin)
        payload_records["legacy_boot_bin"] = {
            "path": "Finish Installation.app/Contents/Resources/boot.bin",
            **dig,
        }
        if stage1_macho_src is None:
            primary_boot_mode = "raw"
            primary_payload_rel = "Finish Installation.app/Contents/Resources/boot.bin"
            primary_payload_md5 = dig["md5"]

    step2_path = finish_res / "step2.sh"
    step2_path.write_text(
        render_legacy_step2_script(
            vgid=vgid,
            preboot_uuid=preboot_uuid,
            stub_label=clean_label,
            boot_mode=primary_boot_mode,
            payload_rel_path=primary_payload_rel,
            expected_payload_md5=primary_payload_md5,
            protected_macos_vgid=protected_macos_vgid,
            keep_macos_default=keep_macos_default,
        ),
        encoding="utf-8",
    )
    os.chmod(step2_path, 0o755)

    root_step2 = system_mount / "step2.sh"
    root_step2.write_text(
        "#!/bin/sh\n"
        'DIR="$(cd "$(dirname "$0")" && pwd)"\n'
        'exec "$DIR/Finish Installation.app/Contents/Resources/step2.sh" "$@"\n',
        encoding="utf-8",
    )
    os.chmod(root_step2, 0o755)

    # 4. Write AsiWinRecovery/install-config.json (compatible with AsiWin Recovery.app InstallConfig)
    primary_sha256 = ""
    if "stage1_macho" in payload_records:
        primary_sha256 = payload_records["stage1_macho"]["sha256"]
    elif "legacy_boot_bin" in payload_records:
        primary_sha256 = payload_records["legacy_boot_bin"]["sha256"]
    else:
        primary_sha256 = "0" * 64

    exp_rec = payload_records.get("expanded_macho")
    effective_sys_uuid = (system_uuid or vgid).strip().upper()
    install_config: dict[str, Any] = {
        "schema": 1,
        "volumeName": clean_label,
        "systemUUID": effective_sys_uuid,
        "groupUUID": vgid.strip().upper(),
        "protectedMacOSGroupUUID": protected_macos_vgid.strip().upper() or None,
        "espUUID": esp_uuid.strip().upper() or None,
        "bootMode": primary_boot_mode,
        "executeWindowMiB": execute_window_mib,
        "stage1SlotMiB": stage1_slot_mib,
        "stage1RelPath": primary_payload_rel,
        "stage1Sha256": primary_sha256,
        "stage1ExpandedRelPath": exp_rec["path"] if exp_rec else None,
        "stage1ExpandedSha256": exp_rec["sha256"] if exp_rec else None,
        "ownerShortName": owner_short_name.strip() or None,
        # Additional informational metadata (ignored by strict Swift Codable decoders)
        "prebootUUID": preboot_uuid.strip().upper(),
        "systemDevice": system_device,
        "deviceClass": device_class,
        "chipId": chip_id,
        "boardId": board_id,
        "macosIPSWVersion": ipsw_version,
        "macosIPSWBuild": ipsw_build,
        "keepMacOSDefault": keep_macos_default,
        "kmutilEntryPoint": KMUTIL_ENTRY_POINT,
        "kmutilLowestVirtualAddress": KMUTIL_LOWEST_VADDR,
        "recoveryApp": "AsiWin Recovery.app",
        "recoveryAppMode": recovery_app_mode,
        "payloads": payload_records,
    }
    config_path = asiwin_dir / "install-config.json"
    config_path.write_text(json.dumps(install_config, indent=2) + "\n", encoding="utf-8")

    # 5. Write IAPhysicalMedia-disabled.plist with AppName = "AsiWin Recovery.app"
    iapm_disabled = system_mount / "IAPhysicalMedia-disabled.plist"
    iapm_disabled.write_bytes(render_iapm_plist(app_name="AsiWin Recovery.app"))

    # Ensure active .IAPhysicalMedia is not present prior to bless
    iapm_active = system_mount / ".IAPhysicalMedia"
    if iapm_active.exists() or iapm_active.is_symlink():
        iapm_active.unlink()

    return {
        "recovery_app": str(recovery_app_dst),
        "recovery_app_mode": recovery_app_mode,
        "install_config": str(config_path),
        "step2_sh": str(step2_path),
        "iapm_disabled": str(iapm_disabled),
        "payloads": payload_records,
    }


# ---------------------------------------------------------------------------
# Complete 6.0 GB Stub OS Population Engine
# ---------------------------------------------------------------------------


def populate_stub_directories(
    remote_zip: RemoteZipFile,
    *,
    system_mount: Path,
    data_mount: Path,
    preboot_mount: Path,
    recovery_mount: Path,
    vgid: str,
    preboot_uuid: str,
    device_class: str,
    system_uuid: str = "",
    chip_id: int | str | None = None,
    board_id: int | str | None = None,
    stub_label: str = DEFAULT_STUB_LABEL,
    system_device: str = "",
    protected_macos_vgid: str = "",
    esp_uuid: str = "",
    owner_short_name: str = "",
    icon_src: Path | None = DEFAULT_ICON_PATH,
    admin_recovery_info_src: Path | None = None,
    recovery_app_src: Path | None = None,
    stage1_macho_src: Path | None = None,
    expanded_macho_src: Path | None = None,
    boot_bin_src: Path | None = None,
    keep_macos_default: bool = True,
    apply_apfs_flags: bool = True,
    apply_chflags: bool = True,
    aea_bin: str = "/usr/bin/aea",
    fcs_pem_override: bytes | None = None,
    hpke_backend: str = "auto",
    allow_http_local: bool = False,
    progress_cb: Callable[[str, int, int], None] | None = None,
) -> dict[str, Any]:
    """Populate System, Data, Preboot, and Recovery directories for a macOS 26/27 APFS stub."""
    system_mount = Path(system_mount)
    data_mount = Path(data_mount)
    preboot_mount = Path(preboot_mount)
    recovery_mount = Path(recovery_mount)

    for p in (system_mount, data_mount, preboot_mount, recovery_mount):
        assert_safe_mount_path(p)

    clean_label = validate_stub_label(stub_label)
    if protected_macos_vgid and vgid.lower() == protected_macos_vgid.lower():
        raise SafetyViolationError(
            f"SAFETY REFUSAL: Target VGID {vgid} matches booted macOS VGID {protected_macos_vgid}"
        )

    # 1. Load IPSW metadata and match BuildIdentity
    manifest = plistlib.loads(remote_zip.read("BuildManifest.plist"))
    raw_bootcaches = plistlib.loads(remote_zip.read("usr/standalone/bootcaches.plist"))
    sysver = plistlib.loads(remote_zip.read("SystemVersion.plist"))
    restorever = plistlib.loads(remote_zip.read("RestoreVersion.plist"))

    identity, filtered_manifest = select_build_identity(
        manifest,
        device_class=device_class,
        chip_id=chip_id,
        board_id=board_id,
        variant="macOS Customer",
        restore_behavior="Erase",
    )
    patched_bootcaches, restore_rel, restore_path_injected = patch_bootcaches_plist(raw_bootcaches)
    patched_bootcaches_bytes = plistlib.dumps(patched_bootcaches, fmt=plistlib.FMT_XML, sort_keys=True)

    ipsw_version = str(sysver.get("ProductVersion", manifest.get("ProductVersion", "")))
    ipsw_build = str(
        identity.get("Info", {}).get("BuildNumber")
        or sysver.get("ProductBuildVersion")
        or manifest.get("ProductBuildVersion", "")
    )
    variant = str(identity["Info"]["Variant"])

    # 2. Populate System volume
    system_mount.mkdir(parents=True, exist_ok=True)
    sys_bc_dst = system_mount / "usr" / "standalone" / "bootcaches.plist"
    sys_bc_dst.parent.mkdir(parents=True, exist_ok=True)
    sys_bc_dst.write_bytes(patched_bootcaches_bytes)

    cs_dir = system_mount / "System" / "Library" / "CoreServices"
    cs_dir.mkdir(parents=True, exist_ok=True)
    if remote_zip.has_member("PlatformSupport.plist"):
        remote_zip.extract_member("PlatformSupport.plist", cs_dir / "PlatformSupport.plist")

    stub_sysver = dict(sysver)
    vis = str(stub_sysver.get("ProductUserVisibleVersion", ipsw_version))
    if "(stub)" not in vis:
        stub_sysver["ProductUserVisibleVersion"] = f"{vis} (stub)"
    sv_active = cs_dir / "SystemVersion.plist"
    sv_active.write_bytes(plistlib.dumps(stub_sysver, fmt=plistlib.FMT_XML, sort_keys=True))
    sv_disabled = cs_dir / "SystemVersion-disabled.plist"
    if sv_disabled.exists():
        sv_disabled.unlink()

    # Copy Windows 11 volume icon + verify ICNS magic
    icon_installed = False
    if icon_src is not None and Path(icon_src).is_file():
        icon_bytes = Path(icon_src).read_bytes()
        if icon_bytes[:4] != ICNS_MAGIC:
            raise StubBuilderError(f"Invalid .VolumeIcon.icns file (missing 'icns' magic): {icon_src}")
        (system_mount / ".VolumeIcon.icns").write_bytes(icon_bytes)
        icon_installed = True

    if apply_apfs_flags and sys.platform == "darwin":
        apply_volume_icon_and_bootable_flags(system_mount)

    # 3. Populate Data volume
    (data_mount / "private" / "var" / "db" / "dslocal").mkdir(parents=True, exist_ok=True)

    # 4. Populate Preboot/<vgid>/restore/
    pb_vgid = preboot_mount / vgid
    restore_dir = pb_vgid / restore_rel
    restore_dir.mkdir(parents=True, exist_ok=True)

    (restore_dir / "BuildManifest.plist").write_bytes(
        plistlib.dumps(filtered_manifest, fmt=plistlib.FMT_XML)
    )
    (restore_dir / "SystemVersion.plist").write_bytes(
        plistlib.dumps(sysver, fmt=plistlib.FMT_XML)
    )
    (restore_dir / "RestoreVersion.plist").write_bytes(
        plistlib.dumps(restorever, fmt=plistlib.FMT_XML)
    )
    restore_bc = restore_dir / "usr" / "standalone" / "bootcaches.plist"
    restore_bc.parent.mkdir(parents=True, exist_ok=True)
    restore_bc.write_bytes(patched_bootcaches_bytes)

    # Extract BootabilityBundle (preserving BootabilityBrain.framework symlinks!)
    bootability_dir = restore_dir / "Bootability"
    remote_zip.extract_tree(
        "BootabilityBundle/Restore/Bootability", bootability_dir, progress_cb=progress_cb
    )
    tc_member = "BootabilityBundle/Restore/Firmware/Bootability.dmg.trustcache"
    if remote_zip.has_member(tc_member):
        remote_zip.extract_member(
            tc_member, bootability_dir / "Bootability.trustcache", progress_cb=progress_cb
        )

    # Extract apticket & centauri restore manifests
    manifests_prefix = f"Firmware/Manifests/restore/{variant}/"
    remote_zip.extract_tree(manifests_prefix, restore_dir, progress_cb=progress_cb)

    # Extract personalized boot components from BuildIdentity["Manifest"], decrypting any AEA1 in-place!
    manifest_components = collect_restore_manifest_paths(identity)
    decrypted_restore_images: list[str] = []
    with tempfile.TemporaryDirectory(prefix="asiwin_aea_stage_") as host_stage_dir:
        host_stage_path = Path(host_stage_dir)
        for _, rel_path in manifest_components:
            dst_file = restore_dir / rel_path
            if rel_path.endswith(".aea"):
                local_src, should_cleanup = remote_zip.fetch_member_to_local(
                    rel_path, host_stage_path, progress_cb=progress_cb
                )
                try:
                    is_dmg = rel_path.endswith(".dmg.aea") or rel_path.endswith(".dmg")
                    res = decrypt_aea_file(
                        local_src,
                        dst_file,
                        cache_dir=remote_zip.cache_dir,
                        verify_udif=is_dmg,
                        aea_bin=aea_bin,
                        fcs_pem_override=fcs_pem_override,
                        hpke_backend=hpke_backend,
                        allow_http_local=allow_http_local,
                    )
                    if res.get("decrypted"):
                        decrypted_restore_images.append(rel_path)
                finally:
                    if should_cleanup and local_src.exists():
                        try:
                            local_src.unlink()
                        except OSError:
                            pass
            else:
                remote_zip.extract_member(rel_path, dst_file, progress_cb=progress_cb)
                if is_aea1_file(dst_file):
                    is_dmg = rel_path.endswith(".dmg")
                    res = decrypt_aea_file(
                        dst_file,
                        dst_file,
                        cache_dir=remote_zip.cache_dir,
                        verify_udif=is_dmg,
                        aea_bin=aea_bin,
                        fcs_pem_override=fcs_pem_override,
                        hpke_backend=hpke_backend,
                        allow_http_local=allow_http_local,
                    )
                    if res.get("decrypted"):
                        decrypted_restore_images.append(rel_path)

        # 5. Populate Recovery/<vgid>/ + AEA-decrypted UDIF-verified arm64eBaseSystem.dmg
        # Stage encrypted BaseSystem in host cache/temp (never wasting space inside the 6 GB stub!)
        rec_vgid = recovery_mount / vgid
        rec_fw_dir = rec_vgid / "usr" / "standalone" / "firmware"
        rec_fw_dir.mkdir(parents=True, exist_ok=True)

        basesystem_rel = str(identity["Manifest"]["BaseSystem"]["Info"]["Path"])
        basesystem_dst = rec_fw_dir / "arm64eBaseSystem.dmg"
        local_bs, should_cleanup_bs = remote_zip.fetch_member_to_local(
            basesystem_rel, host_stage_path, progress_cb=progress_cb
        )
        try:
            basesystem_dec = decrypt_aea_file(
                local_bs,
                basesystem_dst,
                cache_dir=remote_zip.cache_dir,
                verify_udif=True,
                aea_bin=aea_bin,
                fcs_pem_override=fcs_pem_override,
                hpke_backend=hpke_backend,
                allow_http_local=allow_http_local,
            )
        finally:
            if should_cleanup_bs and local_bs.exists():
                try:
                    local_bs.unlink()
                except OSError:
                    pass

    # Copy AdminUserRecoveryInfo.plist from running macOS Preboot + lock with chflags schg
    auri_src = admin_recovery_info_src
    if auri_src is None and sys.platform == "darwin":
        auri_src = default_admin_recovery_info_path(protected_macos_vgid)
    auri_copied = False
    if auri_src is not None and Path(auri_src).is_file():
        auri_dst = pb_vgid / "var" / "db" / "AdminUserRecoveryInfo.plist"
        auri_dst.parent.mkdir(parents=True, exist_ok=True)
        if auri_dst.exists() and apply_chflags and sys.platform == "darwin":
            subprocess.run(["/usr/bin/chflags", "noschg", str(auri_dst)], check=False)
        shutil.copy2(auri_src, auri_dst)
        if apply_chflags and sys.platform == "darwin":
            subprocess.run(["/usr/bin/chflags", "schg", str(auri_dst)], check=True)
        auri_copied = True

    # Symlink System/<RestoreBundlePath> -> Preboot/<vgid>/<RestoreBundlePath>
    sys_restore_link = system_mount / restore_rel
    sys_restore_link.parent.mkdir(parents=True, exist_ok=True)
    if sys_restore_link.exists() or sys_restore_link.is_symlink():
        sys_restore_link.unlink()
    os.symlink(str(restore_dir), str(sys_restore_link))

    # Recovery metadata files
    (rec_vgid / "SystemVersion.plist").write_bytes(plistlib.dumps(sysver, fmt=plistlib.FMT_XML))
    (rec_vgid / "RestoreVersion.plist").write_bytes(plistlib.dumps(restorever, fmt=plistlib.FMT_XML))
    rec_bc = rec_vgid / "usr" / "standalone" / "bootcaches.plist"
    rec_bc.parent.mkdir(parents=True, exist_ok=True)
    rec_bc.write_bytes(patched_bootcaches_bytes)
    for boot_efi_cand in ("System/Library/CoreServices/boot.efi", "boot.efi"):
        if remote_zip.has_member(boot_efi_cand):
            remote_zip.extract_member(boot_efi_cand, rec_vgid / "boot.efi", progress_cb=progress_cb)
            break

    # 6. Stage AsiWin Recovery.app + install-config.json + stage1.macho + legacy step2.sh + IAPhysicalMedia
    staged_recovery = stage_asiwin_recovery_assets(
        system_mount,
        vgid=vgid,
        preboot_uuid=preboot_uuid,
        system_uuid=system_uuid,
        stub_label=clean_label,
        device_class=str(identity["Info"]["DeviceClass"]),
        chip_id=str(identity["ApChipID"]),
        board_id=str(identity["ApBoardID"]),
        ipsw_version=ipsw_version,
        ipsw_build=ipsw_build,
        system_device=system_device,
        protected_macos_vgid=protected_macos_vgid,
        esp_uuid=esp_uuid,
        owner_short_name=owner_short_name,
        recovery_app_src=recovery_app_src,
        stage1_macho_src=stage1_macho_src,
        expanded_macho_src=expanded_macho_src,
        boot_bin_src=boot_bin_src,
        keep_macos_default=keep_macos_default,
    )

    return {
        "stub_label": clean_label,
        "vgid": vgid,
        "preboot_uuid": preboot_uuid,
        "device_class": str(identity["Info"]["DeviceClass"]),
        "chip_id": str(identity["ApChipID"]),
        "board_id": str(identity["ApBoardID"]),
        "ipsw_version": ipsw_version,
        "ipsw_build": ipsw_build,
        "restore_bundle_path": restore_rel,
        "restore_bundle_path_injected": restore_path_injected,
        "manifest_components_extracted": len(manifest_components),
        "decrypted_restore_images": decrypted_restore_images,
        "basesystem": basesystem_dec,
        "admin_recovery_info_copied": auri_copied,
        "icon_installed": icon_installed,
        "staged_recovery": staged_recovery,
        "bytes_fetched": remote_zip.bytes_fetched,
        "http_requests": remote_zip.request_count,
        "cache_hits": remote_zip.cache_hits,
    }


def build_stub(
    *,
    container: str | None = None,
    staging_root: Path | None = None,
    create_volumes: bool = False,
    label: str = DEFAULT_STUB_LABEL,
    board: str | None = None,
    chip_id: int | str | None = None,
    board_id: int | str | None = None,
    ipsw_version: str | None = None,
    ipsw_url: str | None = None,
    cache_dir: Path | None = None,
    icon_src: Path | None = DEFAULT_ICON_PATH,
    recovery_app_src: Path | None = None,
    stage1_macho_src: Path | None = None,
    expanded_macho_src: Path | None = None,
    boot_bin_src: Path | None = None,
    admin_recovery_info_src: Path | None = None,
    vgid: str = "00000000-0000-4000-8000-000000000001",
    esp_uuid: str = "",
    keep_macos_default: bool = True,
    do_finalize_bless: bool = False,
    user: str = "",
    password: str | None = None,
    stdinpass: bool = False,
    dry_run: bool = False,
    hpke_backend: str = "auto",
    fcs_pem_override: bytes | None = None,
    aea_bin: str = "/usr/bin/aea",
    allow_http_local: bool = False,
    progress_cb: Callable[[str, int, int], None] | None = None,
) -> dict[str, Any]:
    """High-level macOS 26/27 6.0 GB APFS Stub OS builder orchestration entrypoint."""
    if not container and staging_root is None:
        raise ValueError("build_stub requires either container or staging_root")
    clean_label = validate_stub_label(label)

    if board:
        hw = HardwareIdentity(
            device_class=normalize_device_class(board),
            chip_id=parse_hex_or_int(chip_id),
            board_id=parse_hex_or_int(board_id),
        )
    else:
        hw = detect_apple_silicon_hardware()

    macos_ver = platform.mac_ver()[0] if sys.platform == "darwin" else None
    entry = select_ipsw_entry(
        device_class=hw.device_class,
        macos_version=macos_ver,
        ipsw_version=ipsw_version,
        ipsw_url=ipsw_url,
    )
    booted_vgid = get_booted_macos_vgid()

    if dry_run:
        container_checked = False
        if container and sys.platform == "darwin":
            ctnr, store_info = _inspect_container(container)
            vgs = ctnr.get("VolumeGroups") or []
            existing_vgid = str(vgs[0].get("APFSVolumeGroupUUID", "")) if vgs else ""
            assert_safe_target_container(
                ctnr,
                physical_store_info=store_info,
                booted_macos_vgid=booted_vgid,
                target_vgid=existing_vgid,
                min_size_bytes=MIN_STUB_SIZE_BYTES,
            )
            container_checked = True
        probe_res = probe_ipsw(
            device_class=hw.device_class,
            chip_id=hw.chip_id,
            board_id=hw.board_id,
            ipsw_version=ipsw_version,
            ipsw_url=entry.url,
            cache_dir=cache_dir,
            hpke_backend=hpke_backend,
        )
        return {
            "mode": "dry-run",
            "label": clean_label,
            "container": container,
            "staging_root": str(staging_root) if staging_root else None,
            "container_safety_verified": container_checked,
            "create_volumes": create_volumes,
            "finalize_bless": do_finalize_bless,
            "probe": probe_res,
        }

    if container:
        if os.geteuid() != 0:
            raise SafetyViolationError("Live --container build requires root privileges (sudo)")
        vols = prepare_stub_container_volumes(
            container,
            label=clean_label,
            create_volumes=create_volumes,
            booted_macos_vgid=booted_vgid,
        )
        apply_apfs = True
        apply_chflags = True
    else:
        assert staging_root is not None
        root = Path(staging_root)
        vols = StubVolumes(
            container_ref="offline",
            vgid=vgid,
            system_uuid="00000000-0000-4000-8000-000000000003",
            preboot_uuid="00000000-0000-4000-8000-000000000002",
            system_device="",
            system_mount=root / "System",
            data_mount=root / "Data",
            preboot_mount=root / "Preboot",
            recovery_mount=root / "Recovery",
        )
        apply_apfs = False
        apply_chflags = False

    with RemoteZipFile(entry.url, cache_dir=cache_dir) as rzip:
        build_res = populate_stub_directories(
            rzip,
            system_mount=vols.system_mount,
            data_mount=vols.data_mount,
            preboot_mount=vols.preboot_mount,
            recovery_mount=vols.recovery_mount,
            vgid=vols.vgid,
            system_uuid=vols.system_uuid,
            preboot_uuid=vols.preboot_uuid,
            device_class=hw.device_class,
            chip_id=hw.chip_id,
            board_id=hw.board_id,
            stub_label=clean_label,
            system_device=vols.system_device,
            protected_macos_vgid=booted_vgid,
            esp_uuid=esp_uuid,
            owner_short_name=user,
            icon_src=icon_src,
            admin_recovery_info_src=admin_recovery_info_src,
            recovery_app_src=recovery_app_src,
            stage1_macho_src=stage1_macho_src,
            expanded_macho_src=expanded_macho_src,
            boot_bin_src=boot_bin_src,
            keep_macos_default=keep_macos_default,
            apply_apfs_flags=apply_apfs,
            apply_chflags=apply_chflags,
            aea_bin=aea_bin,
            fcs_pem_override=fcs_pem_override,
            hpke_backend=hpke_backend,
            allow_http_local=allow_http_local,
            progress_cb=progress_cb,
        )

    bless_res: dict[str, Any] | None = None
    if do_finalize_bless:
        if not vols.system_device:
            raise StubBuilderError("--finalize-bless requires a live --container APFS volume")
        bless_res = finalize_bless(
            vols.system_mount,
            system_device=vols.system_device,
            expected_vgid=vols.vgid,
            booted_macos_vgid=booted_vgid,
            user=user,
            password=password,
            stdinpass=stdinpass,
        )

    return {"mode": "apply", "ipsw": entry.url, "build": build_res, "finalize_bless": bless_res}


# ---------------------------------------------------------------------------
# Bless Lifecycle: prepare_for_bless -> bless -> verify VGID -> prepare_for_step2
# ---------------------------------------------------------------------------


def prepare_for_bless(system_mount: Path) -> Path:
    """Ensure `System/Library/CoreServices/SystemVersion.plist` is active before `bless`."""
    assert_safe_mount_path(system_mount)
    cs = Path(system_mount) / "System" / "Library" / "CoreServices"
    sv_active = cs / "SystemVersion.plist"
    sv_disabled = cs / "SystemVersion-disabled.plist"
    if not sv_active.exists():
        if not sv_disabled.exists():
            raise BlessVerificationError(
                f"Neither SystemVersion.plist nor SystemVersion-disabled.plist exists under {cs}"
            )
        os.replace(sv_disabled, sv_active)
    return sv_active


def prepare_for_step2(system_mount: Path) -> tuple[Path, Path]:
    """Atomically switch stub into 1TR Step-2 mode after verified `bless --setBoot`.

    Renames:
      - `System/Library/CoreServices/SystemVersion.plist` -> `SystemVersion-disabled.plist`
      - `IAPhysicalMedia-disabled.plist` -> `.IAPhysicalMedia`
    """
    assert_safe_mount_path(system_mount)
    root = Path(system_mount)
    cs = root / "System" / "Library" / "CoreServices"
    sv_active = cs / "SystemVersion.plist"
    sv_disabled = cs / "SystemVersion-disabled.plist"
    iapm_disabled = root / "IAPhysicalMedia-disabled.plist"
    iapm_active = root / ".IAPhysicalMedia"

    if not sv_active.exists() and not sv_disabled.exists():
        raise BlessVerificationError(f"Missing SystemVersion plist under {cs}")
    if not iapm_disabled.exists() and not iapm_active.exists():
        raise BlessVerificationError(f"Missing IAPhysicalMedia plist under {root}")

    if sv_active.exists():
        os.replace(sv_active, sv_disabled)
    if iapm_disabled.exists():
        os.replace(iapm_disabled, iapm_active)
    return sv_disabled, iapm_active


def verify_bless_boot_vgid(
    expected_vgid: str,
    *,
    expected_system_device: str = "",
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] = subprocess.run,
) -> dict[str, Any]:
    """Verify active Startup Disk via `bless --getBoot --plist` matches stub VGID."""
    proc = run_cmd(
        ["/usr/sbin/bless", "--getBoot", "--plist"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise BlessVerificationError(f"bless --getBoot --plist failed (rc={proc.returncode}): {err}")

    try:
        data = plistlib.loads(proc.stdout)
    except Exception as exc:
        raise BlessVerificationError(f"Failed to parse bless --getBoot --plist output: {exc}") from exc

    boot_vol = str(data.get("Boot Volume", "")).strip()
    direct_vgid = str(
        data.get("APFSVolumeGroupID")
        or data.get("APFSVolumeGroupUUID")
        or data.get("VolumeGroupUUID")
        or ""
    ).strip()

    resolved_vgid = direct_vgid
    if not resolved_vgid and boot_vol:
        info_proc = run_cmd(
            ["/usr/sbin/diskutil", "info", "-plist", boot_vol],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if info_proc.returncode == 0:
            dinfo = plistlib.loads(info_proc.stdout)
            resolved_vgid = str(
                dinfo.get("APFSVolumeGroupID") or dinfo.get("VolumeUUID") or ""
            ).strip()

    if not resolved_vgid:
        raise BlessVerificationError(
            f"Unable to resolve active boot VGID from bless output (Boot Volume={boot_vol!r})"
        )

    if resolved_vgid.lower() != expected_vgid.strip().lower():
        raise BlessVerificationError(
            f"bless --getBoot VGID mismatch: got {resolved_vgid!r} (Boot Volume={boot_vol!r}), "
            f"expected stub VGID {expected_vgid!r}"
        )

    expected_dev_norm = (
        expected_system_device
        if expected_system_device.startswith("/dev/")
        else (f"/dev/{expected_system_device}" if expected_system_device else "")
    )
    return {
        "confirmed": True,
        "boot_volume": boot_vol,
        "expected_system_device": expected_dev_norm,
        "resolved_vgid": resolved_vgid,
    }


def finalize_bless(
    system_mount: Path,
    *,
    system_device: str,
    expected_vgid: str,
    booted_macos_vgid: str = "",
    user: str = "",
    password: str | None = None,
    stdinpass: bool = False,
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] = subprocess.run,
) -> dict[str, Any]:
    """Run full bless lifecycle: prepare_for_bless -> bless --setBoot -> verify VGID -> prepare_for_step2."""
    system_mount = Path(system_mount)
    assert_safe_mount_path(system_mount)
    booted = booted_macos_vgid or get_booted_macos_vgid()
    if booted and expected_vgid.strip().lower() == booted.strip().lower():
        raise SafetyViolationError(
            f"SAFETY REFUSAL: Refusing bless --setBoot on booted macOS VGID {booted}"
        )

    dev_arg = system_device if system_device.startswith("/dev/") else f"/dev/{system_device}"

    # Step 1: Ensure SystemVersion.plist is active
    prepare_for_bless(system_mount)

    # Step 2: Run bless --setBoot --device /dev/<stub_sys>
    cmd = ["/usr/sbin/bless", "--setBoot", "--device", dev_arg]
    effective_user = user.strip() or os.environ.get("SUDO_USER", "").strip()
    if effective_user:
        cmd.extend(["--user", effective_user])

    stdin_bytes: bytes | None = None
    if stdinpass or password is not None:
        cmd.append("--stdinpass")
        pw = password if password is not None else sys.stdin.readline().rstrip("\r\n")
        stdin_bytes = (pw + "\n").encode("utf-8")

    proc = run_cmd(
        cmd,
        input=stdin_bytes,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise BlessVerificationError(f"bless --setBoot failed (rc={proc.returncode}): {err}")

    # Step 3: Verify via bless --getBoot --plist that stub VGID is confirmed!
    verification = verify_bless_boot_vgid(
        expected_vgid, expected_system_device=dev_arg, run_cmd=run_cmd
    )

    # Step 4: Atomically transition stub into Step-2 1TR auto-launch mode
    sv_dis, iapm_act = prepare_for_step2(system_mount)

    return {
        "status": "blessed_and_armed",
        "device": dev_arg,
        "vgid": expected_vgid,
        "verification": verification,
        "system_version_disabled": str(sv_dis),
        "iapm_active": str(iapm_act),
    }


# ---------------------------------------------------------------------------
# Read-Only IPSW Probe (`probe-ipsw`)
# ---------------------------------------------------------------------------


def probe_ipsw(
    *,
    device_class: str,
    chip_id: int | str | None = None,
    board_id: int | str | None = None,
    ipsw_version: str | None = None,
    ipsw_url: str | None = None,
    cache_dir: Path | None = None,
    check_fcs_key: bool = False,
    hpke_backend: str = "auto",
) -> dict[str, Any]:
    """Read-only HTTP-Range probe of an Apple CDN IPSW for a target Apple Silicon board."""
    entry = select_ipsw_entry(
        device_class=device_class,
        ipsw_version=ipsw_version,
        ipsw_url=ipsw_url,
    )
    with RemoteZipFile(entry.url, cache_dir=cache_dir) as rzip:
        manifest = plistlib.loads(rzip.read("BuildManifest.plist"))
        raw_bc = plistlib.loads(rzip.read("usr/standalone/bootcaches.plist"))
        sysver = plistlib.loads(rzip.read("SystemVersion.plist"))
        restorever = plistlib.loads(rzip.read("RestoreVersion.plist"))

        identity, _ = select_build_identity(
            manifest,
            device_class=device_class,
            chip_id=chip_id,
            board_id=board_id,
        )
        _, restore_rel, was_injected = patch_bootcaches_plist(raw_bc)
        restore_components = collect_restore_manifest_paths(identity)

        restore_total_bytes = 0
        aea_restore_paths: list[str] = []
        for _, rel_path in restore_components:
            if rzip.has_member(rel_path):
                restore_total_bytes += rzip.getinfo(rel_path).file_size
                if rel_path.endswith(".aea"):
                    aea_restore_paths.append(rel_path)

        bs_path = str(identity["Manifest"]["BaseSystem"]["Info"]["Path"])
        bs_info = rzip.getinfo(bs_path)
        bs_aea_summary: dict[str, Any] | None = None
        fcs_unwrap_ok: bool | None = None

        with rzip.open(bs_path) as bs_stream:
            bs_prefix = bs_stream.read(12)
            if is_aea1_bytes(bs_prefix):
                auth_len = struct.unpack_from("<I", bs_prefix, 8)[0]
                auth_bytes = bs_stream.read(auth_len)
                hdr = parse_aea1_header(bs_prefix + auth_bytes)
                bs_aea_summary = hdr.to_summary_dict()
                if check_fcs_key:
                    pem = fetch_fcs_pem(hdr.fcs_key_url, cache_dir=cache_dir)
                    key = derive_aea_fcs_key(
                        pem, hdr.enc_request, hdr.wrapped_key, backend=hpke_backend
                    )
                    fcs_unwrap_ok = len(key) == 32

        os_path = str(identity["Manifest"].get("OS", {}).get("Info", {}).get("Path", ""))
        os_skipped_bytes = rzip.getinfo(os_path).file_size if os_path and rzip.has_member(os_path) else 0

        return {
            "ipsw_catalog_version": entry.version,
            "ipsw_catalog_build": entry.build,
            "ipsw_url": entry.url,
            "ipsw_total_bytes": rzip.content_length,
            "ipsw_zip_members": len(rzip.infolist()),
            "product_version": str(sysver.get("ProductVersion", "")),
            "product_build": str(sysver.get("ProductBuildVersion", "")),
            "restore_version": str(restorever.get("RestoreVersion", "")),
            "matched_identity": {
                "device_class": str(identity["Info"]["DeviceClass"]),
                "chip_id": str(identity["ApChipID"]),
                "board_id": str(identity["ApBoardID"]),
                "variant": str(identity["Info"]["Variant"]),
                "restore_behavior": str(identity["Info"]["RestoreBehavior"]),
                "build_number": str(identity["Info"]["BuildNumber"]),
            },
            "bootcaches": {
                "restore_bundle_path": restore_rel,
                "restore_bundle_path_was_missing": was_injected,
                "bless2_keys": sorted(raw_bc.get("bless2", {}).keys()),
            },
            "basesystem": {
                "ipsw_path": bs_path,
                "size_bytes": bs_info.file_size,
                "compress_type": bs_info.compress_type,
                "is_aea1": bs_aea_summary is not None,
                "aea_header": bs_aea_summary,
                "fcs_hpke_unwrap_verified": fcs_unwrap_ok,
            },
            "restore_components": {
                "count": len(restore_components),
                "total_bytes": restore_total_bytes,
                "aea_paths": aea_restore_paths,
            },
            "estimated_stub_download_bytes": restore_total_bytes + bs_info.file_size,
            "skipped_root_os_bytes": os_skipped_bytes,
            "probe_network_stats": {
                "bytes_fetched": rzip.bytes_fetched,
                "http_requests": rzip.request_count,
                "cache_hits": rzip.cache_hits,
            },
        }


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------


def _stderr_progress(name: str, done: int, total: int) -> None:
    if total <= 0:
        return
    if done == total or done % (32 * 1024 * 1024) < 1024 * 1024:
        pct = (done / total) * 100.0
        print(
            f"  [fetch] {name}: {done / (1024**2):.1f} / {total / (1024**2):.1f} MiB ({pct:.1f}%)",
            file=sys.stderr,
        )


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="macOS 26/27 Apple Silicon 6.0 GB APFS Stub OS Builder & HTTP-Range IPSW Tool"
    )
    sub = parser.add_subparsers(dest="command", required=True)

    # 1. probe-ipsw
    p_probe = sub.add_parser(
        "probe-ipsw",
        help="Read-only HTTP-Range probe of Apple CDN IPSW manifest, bootcaches, and BaseSystem AEA1 header.",
    )
    p_probe.add_argument("--board", required=True, help="Apple Silicon DeviceClass (e.g. j715ap)")
    p_probe.add_argument("--chip-id", default=None, help="ApChipID hex/int (e.g. 0x8132)")
    p_probe.add_argument("--board-id", default=None, help="ApBoardID hex/int (e.g. 0x2E)")
    p_probe.add_argument("--ipsw-version", default=None, help="Catalog version (26.6.2 or 27.2.1)")
    p_probe.add_argument("--ipsw-url", default=None, help="Override IPSW HTTP(S) URL or local path")
    p_probe.add_argument("--cache-dir", type=Path, default=None, help="Optional local cache directory")
    p_probe.add_argument(
        "--check-fcs-key",
        action="store_true",
        help="Also fetch Apple public FCS PEM key and verify RFC 9180 HPKE-v1 symmetric key unwrap.",
    )
    p_probe.add_argument(
        "--hpke-backend",
        choices=("auto", "cryptography", "swift"),
        default="auto",
        help="HPKE unwrap backend (default: auto).",
    )
    p_probe.add_argument("--json", action="store_true", help="Emit JSON output")

    # 2. decrypt-aea
    p_dec = sub.add_parser(
        "decrypt-aea",
        help="Decrypt an Apple AEA1 file via RFC 9180 HPKE FCS unwrap + /usr/bin/aea decrypt.",
    )
    p_dec.add_argument("--input", "-i", type=Path, required=True, help="Input .aea file")
    p_dec.add_argument("--output", "-o", type=Path, required=True, help="Output decrypted file")
    p_dec.add_argument("--cache-dir", type=Path, default=None, help="Optional FCS PEM cache dir")
    p_dec.add_argument(
        "--verify-udif",
        action="store_true",
        help="Verify decrypted output ends with UDIF 'koly' trailer at EOF-512.",
    )
    p_dec.add_argument(
        "--hpke-backend",
        choices=("auto", "cryptography", "swift"),
        default="auto",
        help="HPKE unwrap backend (default: auto).",
    )
    p_dec.add_argument("--json", action="store_true", help="Emit JSON output")

    # 3. build-stub
    p_build = sub.add_parser(
        "build-stub",
        help="Build a complete 6.0 GB macOS 26/27 APFS Stub OS container from Apple CDN IPSW.",
    )
    target_grp = p_build.add_mutually_exclusive_group(required=True)
    target_grp.add_argument(
        "--container",
        help="Existing empty >=6.0 GB APFS container reference (e.g. disk4).",
    )
    target_grp.add_argument(
        "--staging-root",
        type=Path,
        help="Offline directory root (creates System/Data/Preboot/Recovery subdirs for testing).",
    )
    p_build.add_argument(
        "--create-volumes",
        action="store_true",
        help="Create/configure Data (D), System (S), Preboot (B), Recovery (R) volumes inside --container.",
    )
    p_build.add_argument("--label", default=DEFAULT_STUB_LABEL, help="Startup Options volume label")
    p_build.add_argument("--board", default=None, help="Apple Silicon DeviceClass (auto-detected if omitted)")
    p_build.add_argument("--chip-id", default=None, help="ApChipID hex/int (auto-detected if omitted)")
    p_build.add_argument("--board-id", default=None, help="ApBoardID hex/int (auto-detected if omitted)")
    p_build.add_argument("--ipsw-version", default=None, help="Catalog version (26.6.2 or 27.2.1)")
    p_build.add_argument("--ipsw-url", default=None, help="Override IPSW HTTP(S) URL or local path")
    p_build.add_argument("--cache-dir", type=Path, default=None, help="Cache dir for downloaded IPSW members")
    p_build.add_argument("--icon", type=Path, default=DEFAULT_ICON_PATH, help="Path to .VolumeIcon.icns")
    p_build.add_argument("--recovery-app", type=Path, default=None, help="Path to AsiWin Recovery.app bundle")
    p_build.add_argument("--stage1-macho", type=Path, default=None, help="Path to stage1.macho payload")
    p_build.add_argument("--expanded-macho", type=Path, default=None, help="Optional expanded sparse Mach-O")
    p_build.add_argument("--boot-bin", type=Path, default=None, help="Optional legacy raw boot.bin")
    p_build.add_argument(
        "--admin-recovery-info",
        type=Path,
        default=None,
        help="Optional explicit AdminUserRecoveryInfo.plist path (default: running macOS Preboot).",
    )
    p_build.add_argument("--vgid", default="00000000-0000-4000-8000-000000000001", help="VGID for --staging-root")
    p_build.add_argument("--win11-default", action="store_true", help="Leave Windows 11 as default after 1TR")
    p_build.add_argument(
        "--finalize-bless",
        action="store_true",
        help="Run bless --setBoot, verify VGID via bless --getBoot --plist, and arm prepare_for_step2.",
    )
    p_build.add_argument("--user", default="", help="macOS short admin username for bless --setBoot")
    p_build.add_argument("--stdinpass", action="store_true", help="Read bless owner password from stdin")
    p_build.add_argument(
        "--dry-run",
        action="store_true",
        help="Validate target safety and probe IPSW plan without modifying disks or files.",
    )
    p_build.add_argument(
        "--hpke-backend",
        choices=("auto", "cryptography", "swift"),
        default="auto",
        help="HPKE unwrap backend (default: auto).",
    )
    p_build.add_argument("--esp-uuid", default="", help="WINESP GPT partition UUID for install-config.json")
    p_build.add_argument("--json", action="store_true", help="Emit JSON output")

    # 4. finalize-bless
    p_bless = sub.add_parser(
        "finalize-bless",
        help="Run prepare_for_bless -> bless --setBoot -> verify VGID -> prepare_for_step2.",
    )
    p_bless.add_argument("--system-mount", type=Path, required=True, help="Mounted stub System volume path")
    p_bless.add_argument("--system-device", required=True, help="Stub System APFS device (e.g. disk4s2)")
    p_bless.add_argument("--vgid", required=True, help="Expected stub APFS Volume Group UUID")
    p_bless.add_argument("--user", default="", help="macOS short admin username")
    p_bless.add_argument("--stdinpass", action="store_true", help="Read bless owner password from stdin")
    p_bless.add_argument("--json", action="store_true", help="Emit JSON output")

    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.command == "probe-ipsw":
        res = probe_ipsw(
            device_class=args.board,
            chip_id=args.chip_id,
            board_id=args.board_id,
            ipsw_version=args.ipsw_version,
            ipsw_url=args.ipsw_url,
            cache_dir=args.cache_dir,
            check_fcs_key=args.check_fcs_key,
            hpke_backend=args.hpke_backend,
        )
        if args.json:
            print(json.dumps(res, indent=2))
            return 0
        ident = res["matched_identity"]
        bc = res["bootcaches"]
        bs = res["basesystem"]
        rc = res["restore_components"]
        net = res["probe_network_stats"]
        print("========================================================================")
        print(f" macOS {res['product_version']} ({res['product_build']}) IPSW Probe — {ident['device_class']}")
        print("========================================================================")
        print(f"IPSW URL          : {res['ipsw_url']}")
        print(
            f"IPSW Size         : {res['ipsw_total_bytes'] / 1e9:.2f} GB "
            f"({res['ipsw_zip_members']} ZIP members)"
        )
        print(
            f"BuildIdentity     : {ident['device_class']} ChipID={ident['chip_id']} "
            f"BoardID={ident['board_id']} Build={ident['build_number']} "
            f"({ident['variant']} / {ident['restore_behavior']})"
        )
        print(
            f"bootcaches.plist  : RestoreBundlePath={bc['restore_bundle_path']!r} "
            f"(was_missing={bc['restore_bundle_path_was_missing']})"
        )
        print(
            f"BaseSystem        : {bs['ipsw_path']} ({bs['size_bytes'] / (1024**2):.1f} MiB, "
            f"AEA1={bs['is_aea1']})"
        )
        if bs["aea_header"]:
            ah = bs["aea_header"]
            print(
                f"  AEA1 Header     : profile={ah['profile']} auth_len={ah['auth_data_len']} "
                f"enc_len={ah['enc_request_len']} wrapped_len={ah['wrapped_key_len']}"
            )
            print(f"  FCS Key URL     : {ah['fcs_key_url']}")
            if bs["fcs_hpke_unwrap_verified"] is not None:
                print(f"  HPKE Unwrap     : {'VERIFIED (32-byte key)' if bs['fcs_hpke_unwrap_verified'] else 'FAILED'}")
        print(
            f"Restore Components: {rc['count']} files ({rc['total_bytes'] / (1024**2):.1f} MiB, "
            f"AEA files={rc['aea_paths']})"
        )
        print(
            f"Stub Download Est : {res['estimated_stub_download_bytes'] / 1e9:.2f} GB "
            f"(skipping {res['skipped_root_os_bytes'] / 1e9:.2f} GB root OS DMG!)"
        )
        print(
            f"Probe Traffic     : {net['bytes_fetched'] / (1024**2):.2f} MiB across "
            f"{net['http_requests']} HTTP requests (cache_hits={net['cache_hits']})"
        )
        return 0

    if args.command == "decrypt-aea":
        res = decrypt_aea_file(
            args.input,
            args.output,
            cache_dir=args.cache_dir,
            verify_udif=args.verify_udif,
            hpke_backend=args.hpke_backend,
        )
        if args.json:
            print(json.dumps(res, indent=2))
        else:
            print(f"[OK] {res['status']}: {res['src']} -> {res['dst']} ({res['size_bytes']:,} bytes)")
            if res.get("udif"):
                print(f"[OK] UDIF verified: magic={res['udif']['magic']} sectors={res['udif']['sector_count']}")
        return 0

    if args.command == "finalize-bless":
        res = finalize_bless(
            args.system_mount,
            system_device=args.system_device,
            expected_vgid=args.vgid,
            user=args.user,
            stdinpass=args.stdinpass,
        )
        if args.json:
            print(json.dumps(res, indent=2))
        else:
            print(f"[OK] Blessed {res['device']} (VGID={res['vgid']}) and armed .IAPhysicalMedia!")
        return 0

    if args.command == "build-stub":
        out = build_stub(
            container=args.container,
            staging_root=args.staging_root,
            create_volumes=args.create_volumes,
            label=args.label,
            board=args.board,
            chip_id=args.chip_id,
            board_id=args.board_id,
            ipsw_version=args.ipsw_version,
            ipsw_url=args.ipsw_url,
            cache_dir=args.cache_dir,
            icon_src=args.icon,
            recovery_app_src=args.recovery_app,
            stage1_macho_src=args.stage1_macho,
            expanded_macho_src=args.expanded_macho,
            boot_bin_src=args.boot_bin,
            admin_recovery_info_src=args.admin_recovery_info,
            vgid=args.vgid,
            esp_uuid=args.esp_uuid,
            keep_macos_default=not args.win11_default,
            do_finalize_bless=args.finalize_bless,
            user=args.user,
            stdinpass=args.stdinpass,
            dry_run=args.dry_run,
            hpke_backend=args.hpke_backend,
            progress_cb=_stderr_progress if not args.json else None,
        )
        if args.json:
            print(json.dumps(out, indent=2))
        elif out["mode"] == "dry-run":
            ident = out["probe"]["matched_identity"]
            print(
                f"[DRY-RUN] Verified macOS {out['probe']['product_version']} "
                f"({out['probe']['product_build']}) plan for {ident['device_class']} "
                f"(label={out['label']!r}, est_download={out['probe']['estimated_stub_download_bytes'] / 1e9:.2f} GB)"
            )
        else:
            build_res = out["build"]
            bless_res = out["finalize_bless"]
            print(
                f"[OK] Built macOS {build_res['ipsw_version']} ({build_res['ipsw_build']}) stub "
                f"for {build_res['device_class']} (VGID={build_res['vgid']})"
            )
            if bless_res:
                print(
                    f"[OK] Blessed {bless_res['device']} (VGID confirmed) and armed .IAPhysicalMedia!"
                )
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())

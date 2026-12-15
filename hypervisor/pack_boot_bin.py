#!/usr/bin/env python3
"""Pack and verify standalone ASIBOOT0 (m1n1 + UEFI FD + SoC metadata) boot images.

Layout (16 KiB aligned, modeled on windows-on-m1/standalone_image.py):
  [0 .. m1n1_size)                     Raw m1n1.bin
  [m1n1_size .. manifest_offset)       Zero padding to 16 KiB (0x4000) boundary
  [manifest_offset .. +160)            ASIBOOT0 manifest header (CRC32 + SHA256 + explicit_win_flags)
  [+160 .. +232)                       Optional 72-byte MTPFW000 extension header (iff FLAG_MTP_FW)
  [+160/+232 .. +232/+304)             Optional 72-byte BGRTBMP0 extension header (iff FLAG_BGRT_BMP)
  [prev_hdr .. +160)                   Optional 160-byte ASISIG00 Ed25519/A-B extension (iff FLAG_ED25519_SIG | FLAG_AB_SLOT_META)
  [header_end .. manifest_offset+0x4000) Zero padding to 16 KiB boundary
  [manifest_offset + 0x4000 .. +comp)  XZ-compressed UEFI .fd payload
  [+comp .. mtp_start)                 Optional zero padding to 16 KiB boundary (iff FLAG_MTP_FW)
  [mtp_start .. mtp_end)               Optional XZ-compressed MTP trackpad firmware (iff FLAG_MTP_FW)
  [prev_end .. bgrt_start)             Optional zero padding to 16 KiB boundary (iff FLAG_BGRT_BMP)
  [bgrt_start .. EOF)                  Optional XZ-compressed 24-bit BGRT BMP logo (iff FLAG_BGRT_BMP)

Strictly file-to-file: refuses block/character devices and any /dev/ path.
"""

from __future__ import annotations

import argparse
import base64
import binascii
from dataclasses import dataclass
import hashlib
import lzma
from pathlib import Path
import stat
import struct
import sys

IMAGE_MAGIC = b"ASIBOOT0"
FORMAT_VERSION = 1
LAYOUT_VERSION = 1
IMAGE_ALIGNMENT = 0x4000  # 16 KiB Apple Silicon page alignment
MANIFEST_SIZE = 160
MTP_EXT_MAGIC = b"MTPFW000"
MTP_EXT_SIZE = 72
BGRT_EXT_MAGIC = b"BGRTBMP0"
BGRT_EXT_SIZE = 72
BGRT_BMP_HEADER_SIZE = 54
BGRT_BMP_MAX_SIZE = 4 * 1024 * 1024  # Matches AsiWinAcpiDxe TryInstallOptionalBgrt 4 MiB cap
BGRT_BMP_MAX_DIM = 0xFFFF

# Wave 12 Phase 3 ASISIG00 (160-byte) Ed25519 Signature & A/B Slot Extension Header
ASISIG_EXT_MAGIC = b"ASISIG00"
ASISIG_EXT_VERSION = 1
ASISIG_EXT_SIZE = 160
ASISIG_ALG_NONE = 0
ASISIG_ALG_ED25519 = 1
ASISIG_DOMAIN = b"ASIBOOT0-SIG-V1"
ASISIG_DEFAULT_MAX_STRIKES = 3

# Little-endian 160-byte naturally aligned manifest header:
#   magic(8), format_version(H), header_size(H), flags(I), chip_id(I),
#   soc_name(16s), layout_version(I), m1n1_size(Q), payload_offset(Q),
#   compressed_size(Q), uncompressed_size(Q), m1n1_crc32(I), payload_crc32(I),
#   header_crc32(I), reserved(I), m1n1_sha256(32s), payload_sha256(32s),
#   explicit_win_flags(Q)  [former reserved_tail[8]; 0 preserves v1 flag derivation]
_MANIFEST = struct.Struct("<8sHHII16sIQQQQIIII32s32sQ")
_HEADER_CRC32_OFFSET = struct.calcsize("<8sHHII16sIQQQQII")
assert _MANIFEST.size == MANIFEST_SIZE
assert _HEADER_CRC32_OFFSET == 80

# Optional 72-byte naturally aligned MTP trackpad firmware extension at manifest_offset + 160:
#   magic(8), mtp_fw_offset(Q), mtp_fw_size(Q), mtp_fw_compressed_size(Q),
#   mtp_fw_crc32(I), ext_crc32(I), mtp_fw_sha256(32s)
_MTP_EXT = struct.Struct("<8sQQQII32s")
_MTP_EXT_CRC32_OFFSET = struct.calcsize("<8sQQQI")
assert _MTP_EXT.size == MTP_EXT_SIZE
assert _MTP_EXT_CRC32_OFFSET == 36

# Optional 72-byte naturally aligned BGRT boot-logo extension placed immediately after
# manifest (+160) or MTPFW000 (+232) iff FLAG_BGRT_BMP is set:
#   magic(8), bgrt_offset(Q), bgrt_size(Q), bgrt_compressed_size(Q),
#   bgrt_crc32(I), ext_crc32(I), bgrt_sha256(32s)
_BGRT_EXT = struct.Struct("<8sQQQII32s")
_BGRT_EXT_CRC32_OFFSET = struct.calcsize("<8sQQQI")
assert _BGRT_EXT.size == BGRT_EXT_SIZE
assert _BGRT_EXT_CRC32_OFFSET == 36

# Optional 160-byte naturally aligned ASISIG00 Ed25519 signature + A/B slot extension header:
#   magic(8), version(H), header_size(H), sig_alg(H), ab_slot(B), slot_state(B),
#   build_profile(B), boot_strikes_max(B), reserved0(H), ext_crc32(I),
#   rollback_epoch(Q), signer_pubkey(32s), signed_manifest_sha256(32s), signature(64s)
_ASISIG_EXT = struct.Struct("<8sHHHBBBBHIQ32s32s64s")
_ASISIG_EXT_CRC32_OFFSET = struct.calcsize("<8sHHHBBBBH")
assert _ASISIG_EXT.size == ASISIG_EXT_SIZE
assert _ASISIG_EXT_CRC32_OFFSET == 20

_BMP_FILE_HDR = struct.Struct("<2sIHHI")
_BMP_DIB_HDR = struct.Struct("<IiiHHIIIIII")
assert _BMP_FILE_HDR.size + _BMP_DIB_HDR.size == BGRT_BMP_HEADER_SIZE

# Manifest feature flags (bits [15:0] only; [31:16] are reserved for legacy explicit win_flags)
FLAG_DISPLAY_PHYSICAL = 1 << 0
FLAG_DISPLAY_VIRTUAL = 1 << 1
FLAG_DEBUG_UART = 1 << 2
FLAG_ED25519_SIG = 1 << 3
FLAG_AB_SLOT_META = 1 << 4
FLAG_VMID1_ISOLATION = 1 << 8
FLAG_PCIE_HANDOFF = 1 << 9
FLAG_XHCI_HANDOFF = 1 << 10
FLAG_BGRT_XZ = 1 << 11
FLAG_XZ_PAYLOAD = 1 << 12
FLAG_MTP_FW = 1 << 13
FLAG_MTP_XZ = 1 << 14
FLAG_BGRT_BMP = 1 << 15

# Canonical Wave 12-13 64-bit explicit_win_flags bits (specs/platform_abi.json)
HV_WIN_FLAG_THIN_EL2_WX = 1 << 28
HV_WIN_FLAG_NV2_NESTED = 1 << 29
HV_WIN_FLAG_NV2_VBS = 1 << 30
HV_WIN_FLAG_NVRAM_AUTH = 1 << 31
HV_WIN_FLAG_ANS_LBA_FIREWALL = 1 << 32
HV_WIN_FLAG_DMA_DART_LOCKDOWN = 1 << 33
HV_WIN_FLAG_BLACKBOX_RAMOOPS = 1 << 34

BOOT_PROFILES: dict[str, int] = {
    "wave11": 0x01CF13BF,
    "wave11-direct-icc": 0x03CF13BF,
    "wave12-gaming-wx": 0x0000000793CF13BF,
    "wave13-security-nv2": 0x00000007F3CF13BF,
}

AB_SLOTS: dict[str, int] = {"a": 0, "b": 1}
AB_SLOT_NAMES: dict[int, str] = {0: "a", 1: "b"}

SLOT_STATES: dict[str, int] = {"inactive": 0, "active": 1, "trial": 2, "confirmed": 3}
SLOT_STATE_NAMES: dict[int, str] = {0: "inactive", 1: "active", 2: "trial", 3: "confirmed"}

BUILD_PROFILES: dict[str, int] = {"dev": 0, "beta": 1, "prod": 2}
BUILD_PROFILE_NAMES: dict[int, str] = {0: "dev", 1: "beta", 2: "prod"}

DEFAULT_FLAGS = (
    FLAG_DISPLAY_PHYSICAL
    | FLAG_VMID1_ISOLATION
    | FLAG_PCIE_HANDOFF
    | FLAG_XHCI_HANDOFF
    | FLAG_XZ_PAYLOAD
)

SOC_TABLE: dict[str, tuple[int, str, int]] = {
    "t6041": (0x6041, "t6041", 42),
    "t6040": (0x6040, "t6040", 42),
    "t8132": (0x8132, "t8132", 42),
    "t8112": (0x8112, "t8112", 36),
    "t6021": (0x6021, "t6021", 42),
    "t8103": (0x8103, "t8103", 36),
}


class BootImageError(ValueError):
    """Raised when an ASIBOOT0 image fails format, bounds, CRC32, or SHA256 checks."""


@dataclass(frozen=True)
class BgrtBmpInfo:
    width: int
    height: int
    file_size: int
    row_bytes: int
    pixel_bytes: int


@dataclass(frozen=True)
class AsiBootManifest:
    manifest_offset: int
    format_version: int
    header_size: int
    flags: int
    chip_id: int
    soc_name: str
    layout_version: int
    m1n1_size: int
    payload_offset: int
    compressed_size: int
    uncompressed_size: int
    m1n1_crc32: int
    payload_crc32: int
    header_crc32: int
    m1n1_sha256: bytes
    payload_sha256: bytes
    explicit_win_flags: int = 0
    mtp_fw_offset: int = 0
    mtp_fw_size: int = 0
    mtp_fw_compressed_size: int = 0
    mtp_fw_crc32: int = 0
    mtp_fw_ext_crc32: int = 0
    mtp_fw_sha256: bytes = b""
    bgrt_offset: int = 0
    bgrt_size: int = 0
    bgrt_compressed_size: int = 0
    bgrt_crc32: int = 0
    bgrt_ext_crc32: int = 0
    bgrt_sha256: bytes = b""
    bgrt_width: int = 0
    bgrt_height: int = 0
    has_asisig: bool = False
    sig_alg: int = 0
    ab_slot: int = 0
    slot_state: int = 0
    build_profile: int = 0
    boot_strikes_max: int = 0
    asisig_ext_crc32: int = 0
    rollback_epoch: int = 0
    signer_pubkey: bytes = b""
    signed_manifest_sha256: bytes = b""
    signature: bytes = b""


# ---------------------------------------------------------------------------
# Self-Contained RFC 8032 Ed25519 (cryptography fast-path + pure-Python stdlib fallback)
# ---------------------------------------------------------------------------

_ED25519_P = (1 << 255) - 19
_ED25519_L = (1 << 252) + 27742317777372353535851937790883648493
_ED25519_D = (-121665 * pow(121666, _ED25519_P - 2, _ED25519_P)) % _ED25519_P
_ED25519_I = pow(2, (_ED25519_P - 1) // 4, _ED25519_P)
_ED25519_BY = (4 * pow(5, _ED25519_P - 2, _ED25519_P)) % _ED25519_P


def _ed_recover_x(y: int, sign: int) -> int | None:
    if y >= _ED25519_P:
        return None
    x2 = ((y * y - 1) * pow((_ED25519_D * y * y + 1) % _ED25519_P, _ED25519_P - 2, _ED25519_P)) % _ED25519_P
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (_ED25519_P + 3) // 8, _ED25519_P)
    if (x * x - x2) % _ED25519_P != 0:
        x = (x * _ED25519_I) % _ED25519_P
    if (x * x - x2) % _ED25519_P != 0:
        return None
    if (x & 1) != sign:
        x = _ED25519_P - x
    return x


_ED25519_BX = _ed_recover_x(_ED25519_BY, 0)
assert _ED25519_BX is not None
_ED25519_B = (_ED25519_BX, _ED25519_BY, 1, (_ED25519_BX * _ED25519_BY) % _ED25519_P)
_ED25519_ID = (0, 1, 1, 0)


def _ed_point_add(
    p: tuple[int, int, int, int], q: tuple[int, int, int, int]
) -> tuple[int, int, int, int]:
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    a = ((y1 - x1) * (y2 - x2)) % _ED25519_P
    b = ((y1 + x1) * (y2 + x2)) % _ED25519_P
    c = (2 * t1 * t2 * _ED25519_D) % _ED25519_P
    d = (2 * z1 * z2) % _ED25519_P
    e = (b - a) % _ED25519_P
    f = (d - c) % _ED25519_P
    g = (d + c) % _ED25519_P
    h = (b + a) % _ED25519_P
    return (
        (e * f) % _ED25519_P,
        (g * h) % _ED25519_P,
        (f * g) % _ED25519_P,
        (e * h) % _ED25519_P,
    )


def _ed_point_mul(s: int, pt: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    r = _ED25519_ID
    q = pt
    while s > 0:
        if s & 1:
            r = _ed_point_add(r, q)
        q = _ed_point_add(q, q)
        s >>= 1
    return r


def _ed_point_encode(pt: tuple[int, int, int, int]) -> bytes:
    x, y, z, _ = pt
    zi = pow(z, _ED25519_P - 2, _ED25519_P)
    ax = (x * zi) % _ED25519_P
    ay = (y * zi) % _ED25519_P
    enc = bytearray(ay.to_bytes(32, "little"))
    enc[31] |= (ax & 1) << 7
    return bytes(enc)


def _ed_point_decode(enc: bytes) -> tuple[int, int, int, int] | None:
    if len(enc) != 32:
        return None
    y = int.from_bytes(enc, "little")
    sign = (y >> 255) & 1
    y &= (1 << 255) - 1
    x = _ed_recover_x(y, sign)
    if x is None:
        return None
    return (x, y, 1, (x * y) % _ED25519_P)


def _ed25519_pure_public_from_seed(seed: bytes) -> bytes:
    if len(seed) != 32:
        raise BootImageError(f"Ed25519 private seed must be 32 bytes, got {len(seed)}")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return _ed_point_encode(_ed_point_mul(a, _ED25519_B))


def _ed25519_pure_sign(seed: bytes, msg: bytes) -> bytes:
    if len(seed) != 32:
        raise BootImageError(f"Ed25519 private seed must be 32 bytes, got {len(seed)}")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    prefix = h[32:]
    pub = _ed_point_encode(_ed_point_mul(a, _ED25519_B))
    r = int.from_bytes(hashlib.sha512(prefix + msg).digest(), "little") % _ED25519_L
    r_enc = _ed_point_encode(_ed_point_mul(r, _ED25519_B))
    k = int.from_bytes(hashlib.sha512(r_enc + pub + msg).digest(), "little") % _ED25519_L
    s = (r + k * a) % _ED25519_L
    return r_enc + s.to_bytes(32, "little")


def _ed25519_pure_verify(pubkey: bytes, msg: bytes, sig: bytes) -> bool:
    if len(pubkey) != 32 or len(sig) != 64:
        return False
    a_pt = _ed_point_decode(pubkey)
    r_pt = _ed_point_decode(sig[:32])
    if a_pt is None or r_pt is None:
        return False
    s = int.from_bytes(sig[32:], "little")
    if s >= _ED25519_L:
        return False
    k = int.from_bytes(hashlib.sha512(sig[:32] + pubkey + msg).digest(), "little") % _ED25519_L
    lhs = _ed_point_encode(_ed_point_mul(s, _ED25519_B))
    rhs = _ed_point_encode(_ed_point_add(r_pt, _ed_point_mul(k, a_pt)))
    return lhs == rhs


try:
    from cryptography.exceptions import InvalidSignature as _CryptoInvalidSig
    from cryptography.hazmat.primitives import serialization as _crypto_ser
    from cryptography.hazmat.primitives.asymmetric.ed25519 import (
        Ed25519PrivateKey as _CryptoEd25519Priv,
        Ed25519PublicKey as _CryptoEd25519Pub,
    )

    _HAS_CRYPTOGRAPHY = True
except Exception:  # pragma: no cover - pure-Python fallback path
    _HAS_CRYPTOGRAPHY = False

_PKCS8_ED25519_PREFIX = bytes.fromhex("302e020100300506032b657004220420")
_SPKI_ED25519_PREFIX = bytes.fromhex("302a300506032b6570032100")


def _decode_pem_der(raw: bytes, expected_label: str) -> bytes | None:
    text = raw.decode("ascii", errors="ignore").strip()
    begin = f"-----BEGIN {expected_label}-----"
    end = f"-----END {expected_label}-----"
    if begin not in text or end not in text:
        return None
    body = text.split(begin, 1)[1].split(end, 1)[0]
    b64 = "".join(body.split())
    try:
        return base64.b64decode(b64, validate=True)
    except Exception as exc:
        raise BootImageError(f"invalid PEM encoding for {expected_label}") from exc


def load_ed25519_private_seed(raw_or_path: bytes | Path) -> bytes:
    """Load a 32-byte Ed25519 private seed from raw bytes, hex text, or PKCS#8 PEM."""
    if isinstance(raw_or_path, Path):
        _assert_safe_regular_path(raw_or_path, "sign-ed25519")
        raw = raw_or_path.read_bytes()
    else:
        raw = raw_or_path

    if len(raw) == 32:
        return raw

    # Try PEM PKCS#8
    if b"-----BEGIN" in raw:
        if _HAS_CRYPTOGRAPHY:
            try:
                key = _crypto_ser.load_pem_private_key(raw, password=None)
                if not isinstance(key, _CryptoEd25519Priv):
                    raise BootImageError("PEM private key is not Ed25519")
                return key.private_bytes(
                    _crypto_ser.Encoding.Raw,
                    _crypto_ser.PrivateFormat.Raw,
                    _crypto_ser.NoEncryption(),
                )
            except BootImageError:
                raise
            except Exception as exc:
                raise BootImageError(f"failed to parse Ed25519 private PEM: {exc}") from exc
        der = _decode_pem_der(raw, "PRIVATE KEY")
        if der and len(der) == len(_PKCS8_ED25519_PREFIX) + 32 and der.startswith(_PKCS8_ED25519_PREFIX):
            return der[len(_PKCS8_ED25519_PREFIX) :]
        raise BootImageError("unsupported Ed25519 PKCS#8 PEM private key")

    # Try 64-char ASCII hex
    stripped = raw.strip()
    if len(stripped) == 64:
        try:
            return bytes.fromhex(stripped.decode("ascii"))
        except Exception:
            pass

    raise BootImageError(
        f"unsupported Ed25519 private key format ({len(raw)} bytes; expected 32B raw, 64-char hex, or PKCS#8 PEM)"
    )


def load_ed25519_public_key(raw_or_path: bytes | Path) -> bytes:
    """Load a 32-byte Ed25519 public key from raw bytes, hex text, or SPKI PEM."""
    if isinstance(raw_or_path, Path):
        _assert_safe_regular_path(raw_or_path, "verify-ed25519")
        raw = raw_or_path.read_bytes()
    else:
        raw = raw_or_path

    if len(raw) == 32:
        return raw

    if b"-----BEGIN" in raw:
        if _HAS_CRYPTOGRAPHY:
            try:
                key = _crypto_ser.load_pem_public_key(raw)
                if not isinstance(key, _CryptoEd25519Pub):
                    raise BootImageError("PEM public key is not Ed25519")
                return key.public_bytes(_crypto_ser.Encoding.Raw, _crypto_ser.PublicFormat.Raw)
            except BootImageError:
                raise
            except Exception as exc:
                raise BootImageError(f"failed to parse Ed25519 public PEM: {exc}") from exc
        der = _decode_pem_der(raw, "PUBLIC KEY")
        if der and len(der) == len(_SPKI_ED25519_PREFIX) + 32 and der.startswith(_SPKI_ED25519_PREFIX):
            return der[len(_SPKI_ED25519_PREFIX) :]
        raise BootImageError("unsupported Ed25519 SPKI PEM public key")

    stripped = raw.strip()
    if len(stripped) == 64:
        try:
            return bytes.fromhex(stripped.decode("ascii"))
        except Exception:
            pass

    raise BootImageError(
        f"unsupported Ed25519 public key format ({len(raw)} bytes; expected 32B raw, 64-char hex, or SPKI PEM)"
    )


def ed25519_public_from_seed(seed: bytes) -> bytes:
    if len(seed) != 32:
        raise BootImageError(f"Ed25519 private seed must be 32 bytes, got {len(seed)}")
    if _HAS_CRYPTOGRAPHY:
        return _CryptoEd25519Priv.from_private_bytes(seed).public_key().public_bytes(
            _crypto_ser.Encoding.Raw, _crypto_ser.PublicFormat.Raw
        )
    return _ed25519_pure_public_from_seed(seed)


def ed25519_sign(seed: bytes, msg: bytes) -> bytes:
    if len(seed) != 32:
        raise BootImageError(f"Ed25519 private seed must be 32 bytes, got {len(seed)}")
    if _HAS_CRYPTOGRAPHY:
        return _CryptoEd25519Priv.from_private_bytes(seed).sign(msg)
    return _ed25519_pure_sign(seed, msg)


def ed25519_verify(pubkey: bytes, msg: bytes, sig: bytes) -> bool:
    if len(pubkey) != 32 or len(sig) != 64:
        return False
    # Always enforce RFC 8032 strict non-malleability (S < L)
    if int.from_bytes(sig[32:], "little") >= _ED25519_L:
        return False
    if _HAS_CRYPTOGRAPHY:
        try:
            _CryptoEd25519Pub.from_public_bytes(pubkey).verify(sig, msg)
            return True
        except (_CryptoInvalidSig, ValueError):
            return False
    return _ed25519_pure_verify(pubkey, msg, sig)


def validate_bgrt_bmp(bmp_data: bytes) -> BgrtBmpInfo:
    """Validate an ACPI 6.5 BGRT 24-bit uncompressed bottom-up BMP payload.

    Enforces the exact bounds and BITMAPINFOHEADER contract checked by
    AsiWinAcpiDxe::TryInstallOptionalBgrt() before exposing a BGRT table.
    """
    if not bmp_data:
        raise BootImageError("BGRT BMP image is empty")
    size = len(bmp_data)
    if size < BGRT_BMP_HEADER_SIZE:
        raise BootImageError(
            f"BGRT BMP too small: {size} bytes (minimum {BGRT_BMP_HEADER_SIZE})"
        )
    if size > BGRT_BMP_MAX_SIZE:
        raise BootImageError(
            f"BGRT BMP exceeds 4 MiB ACPI reclaim limit: {size:,} bytes"
        )

    sig, bf_size, _res1, _res2, bf_off_bits = _BMP_FILE_HDR.unpack_from(bmp_data, 0)
    if sig != b"BM":
        raise BootImageError(f"invalid BGRT BMP signature {sig!r} (expected b'BM')")
    if bf_size != size:
        raise BootImageError(
            f"BGRT BMP declared file size {bf_size} does not match actual size {size}"
        )
    if bf_off_bits != BGRT_BMP_HEADER_SIZE:
        raise BootImageError(
            f"BGRT BMP pixel offset {bf_off_bits} unsupported (expected {BGRT_BMP_HEADER_SIZE})"
        )

    (
        bi_size,
        bi_width,
        bi_height,
        bi_planes,
        bi_bit_count,
        bi_compression,
        _bi_size_image,
        _bi_x_ppm,
        _bi_y_ppm,
        _bi_clr_used,
        _bi_clr_important,
    ) = _BMP_DIB_HDR.unpack_from(bmp_data, _BMP_FILE_HDR.size)

    if bi_size != 40:
        raise BootImageError(
            f"BGRT BMP DIB header size {bi_size} unsupported (expected 40-byte BITMAPINFOHEADER)"
        )
    if bi_planes != 1:
        raise BootImageError(f"BGRT BMP planes={bi_planes} invalid (expected 1)")
    if bi_bit_count != 24:
        raise BootImageError(
            f"BGRT BMP bit depth {bi_bit_count} unsupported (expected 24-bit RGB)"
        )
    if bi_compression != 0:
        raise BootImageError(
            f"BGRT BMP compression={bi_compression} unsupported (expected 0 / BI_RGB)"
        )
    if bi_width <= 0 or bi_height <= 0:
        raise BootImageError(
            f"BGRT BMP dimensions {bi_width}x{bi_height} invalid (must be positive bottom-up)"
        )
    if bi_width > BGRT_BMP_MAX_DIM or bi_height > BGRT_BMP_MAX_DIM:
        raise BootImageError(
            f"BGRT BMP dimensions {bi_width}x{bi_height} exceed {BGRT_BMP_MAX_DIM} limit"
        )

    row_bytes = ((bi_width * 3) + 3) & ~3
    pixel_bytes = row_bytes * bi_height
    if BGRT_BMP_HEADER_SIZE + pixel_bytes > size:
        raise BootImageError(
            f"BGRT BMP truncated pixel payload: need {BGRT_BMP_HEADER_SIZE + pixel_bytes} bytes, "
            f"got {size}"
        )

    return BgrtBmpInfo(
        width=bi_width,
        height=bi_height,
        file_size=size,
        row_bytes=row_bytes,
        pixel_bytes=pixel_bytes,
    )


def _align_up(value: int, alignment: int = IMAGE_ALIGNMENT) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def _assert_safe_regular_path(path: Path, role: str) -> None:
    """Strictly refuse /dev/* paths and any block/char device."""
    raw = str(path)
    resolved = str(path.resolve())
    if raw.startswith("/dev/") or resolved.startswith("/dev/"):
        raise BootImageError(f"refusing device path for {role}: {path}")
    if path.exists():
        st = path.stat()
        if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode):
            raise BootImageError(f"refusing block/char device for {role}: {path}")


def _pack_header_bytes(
    *,
    flags: int,
    chip_id: int,
    soc_name: str,
    m1n1_size: int,
    payload_offset: int,
    compressed_size: int,
    uncompressed_size: int,
    m1n1_crc32: int,
    payload_crc32: int,
    header_crc32: int,
    m1n1_sha256: bytes,
    payload_sha256: bytes,
    explicit_win_flags: int = 0,
) -> bytes:
    soc_raw = soc_name.encode("ascii")
    if len(soc_raw) >= 16:
        raise BootImageError(f"SoC name too long: {soc_name!r}")
    soc_padded = soc_raw + b"\0" * (16 - len(soc_raw))
    return _MANIFEST.pack(
        IMAGE_MAGIC,
        FORMAT_VERSION,
        MANIFEST_SIZE,
        flags,
        chip_id,
        soc_padded,
        LAYOUT_VERSION,
        m1n1_size,
        payload_offset,
        compressed_size,
        uncompressed_size,
        m1n1_crc32,
        payload_crc32,
        header_crc32,
        0,
        m1n1_sha256,
        payload_sha256,
        explicit_win_flags,
    )


def _pack_mtp_ext_bytes(
    *,
    mtp_fw_offset: int,
    mtp_fw_size: int,
    mtp_fw_compressed_size: int,
    mtp_fw_crc32: int,
    ext_crc32: int,
    mtp_fw_sha256: bytes,
) -> bytes:
    return _MTP_EXT.pack(
        MTP_EXT_MAGIC,
        mtp_fw_offset,
        mtp_fw_size,
        mtp_fw_compressed_size,
        mtp_fw_crc32,
        ext_crc32,
        mtp_fw_sha256,
    )


def _pack_bgrt_ext_bytes(
    *,
    bgrt_offset: int,
    bgrt_size: int,
    bgrt_compressed_size: int,
    bgrt_crc32: int,
    ext_crc32: int,
    bgrt_sha256: bytes,
) -> bytes:
    return _BGRT_EXT.pack(
        BGRT_EXT_MAGIC,
        bgrt_offset,
        bgrt_size,
        bgrt_compressed_size,
        bgrt_crc32,
        ext_crc32,
        bgrt_sha256,
    )


def _pack_asisig_ext_bytes(
    *,
    sig_alg: int,
    ab_slot: int,
    slot_state: int,
    build_profile: int,
    boot_strikes_max: int,
    ext_crc32: int,
    rollback_epoch: int,
    signer_pubkey: bytes,
    signed_manifest_sha256: bytes,
    signature: bytes,
) -> bytes:
    return _ASISIG_EXT.pack(
        ASISIG_EXT_MAGIC,
        ASISIG_EXT_VERSION,
        ASISIG_EXT_SIZE,
        sig_alg,
        ab_slot,
        slot_state,
        build_profile,
        boot_strikes_max,
        0,
        ext_crc32,
        rollback_epoch,
        signer_pubkey,
        signed_manifest_sha256,
        signature,
    )


def _compute_asisig_manifest_digest(
    manifest_160: bytes,
    mtp_ext_72: bytes,
    bgrt_ext_72: bytes,
    asisig_prefix_20: bytes,
    rollback_epoch: int,
    signer_pubkey: bytes,
) -> bytes:
    h = hashlib.sha256()
    h.update(manifest_160)
    if mtp_ext_72:
        h.update(mtp_ext_72)
    if bgrt_ext_72:
        h.update(bgrt_ext_72)
    h.update(asisig_prefix_20)
    h.update(struct.pack("<Q", rollback_epoch))
    h.update(signer_pubkey)
    return h.digest()


def _resolve_profile_win_flags(profile: str | None, win_flags: int) -> int:
    if profile is None:
        return win_flags
    key = profile.lower().strip().replace("_", "-")
    if key not in BOOT_PROFILES:
        raise BootImageError(
            f"unsupported boot profile {profile!r}; supported: {', '.join(sorted(BOOT_PROFILES))}"
        )
    profile_wf = BOOT_PROFILES[key]
    if win_flags != 0 and win_flags != profile_wf:
        raise BootImageError(
            f"conflicting --profile {profile!r} ({profile_wf:#018x}) and --win-flags ({win_flags:#018x})"
        )
    return profile_wf


def pack_boot_image(
    m1n1: bytes,
    uefi_fd: bytes,
    soc: str,
    flags: int = DEFAULT_FLAGS,
    *,
    win_flags: int = 0,
    profile: str | None = None,
    mtp_fw: bytes | None = None,
    bgrt_bmp: bytes | None = None,
    ed25519_privkey: bytes | None = None,
    ab_slot: str | None = None,
    slot_state: str | None = None,
    rollback_epoch: int | None = None,
    build_profile: str | None = None,
    boot_strikes_max: int = ASISIG_DEFAULT_MAX_STRIKES,
) -> tuple[bytes, AsiBootManifest]:
    """Bundle m1n1.bin + UEFI .fd + optional MTP FW / BGRT BMP / ASISIG00 into ASIBOOT0."""
    if not m1n1:
        raise BootImageError("m1n1 image is empty")
    if not uefi_fd:
        raise BootImageError("UEFI FD image is empty")
    if not (0 <= flags <= 0xFFFFFFFF):
        raise BootImageError(f"flags out of 32-bit unsigned range: {flags:#x}")
    if not (0 <= win_flags <= 0xFFFFFFFFFFFFFFFF):
        raise BootImageError(f"win_flags out of 64-bit unsigned range: {win_flags:#x}")

    effective_win_flags = _resolve_profile_win_flags(profile, win_flags)

    effective_flags = flags
    if mtp_fw is not None:
        if not mtp_fw:
            raise BootImageError("MTP firmware image is empty")
        effective_flags |= FLAG_MTP_FW | FLAG_MTP_XZ
    else:
        if flags & (FLAG_MTP_FW | FLAG_MTP_XZ):
            raise BootImageError("FLAG_MTP_FW/FLAG_MTP_XZ requires an MTP firmware payload")

    bgrt_info: BgrtBmpInfo | None = None
    if bgrt_bmp is not None:
        bgrt_info = validate_bgrt_bmp(bgrt_bmp)
        effective_flags |= FLAG_BGRT_BMP | FLAG_BGRT_XZ
    else:
        if flags & (FLAG_BGRT_BMP | FLAG_BGRT_XZ):
            raise BootImageError("FLAG_BGRT_BMP/FLAG_BGRT_XZ requires a BGRT BMP payload")

    # Wave 12 ASISIG00 Ed25519 signature + A/B slot metadata (bits 3..4; NEVER touches [31:16])
    want_ab_meta = any(
        x is not None for x in (ab_slot, slot_state, rollback_epoch, build_profile)
    ) or bool(flags & FLAG_AB_SLOT_META)
    want_ed25519 = ed25519_privkey is not None
    if (flags & FLAG_ED25519_SIG) and not want_ed25519:
        raise BootImageError("FLAG_ED25519_SIG requires an Ed25519 private key")

    has_asisig = want_ed25519 or want_ab_meta
    ed_seed: bytes | None = None
    ab_slot_val = 0
    slot_state_val = 0
    build_profile_val = 0
    rollback_epoch_val = 0
    strikes_max_val = 0
    if has_asisig:
        effective_flags |= FLAG_AB_SLOT_META
        if want_ed25519:
            assert ed25519_privkey is not None
            ed_seed = load_ed25519_private_seed(ed25519_privkey)
            effective_flags |= FLAG_ED25519_SIG

        slot_key = (ab_slot if ab_slot is not None else "a").lower().strip()
        if slot_key not in AB_SLOTS:
            raise BootImageError(f"unsupported ab_slot {ab_slot!r}; expected 'a' or 'b'")
        ab_slot_val = AB_SLOTS[slot_key]

        state_key = (slot_state if slot_state is not None else "active").lower().strip()
        if state_key not in SLOT_STATES:
            raise BootImageError(
                f"unsupported slot_state {slot_state!r}; expected one of {', '.join(SLOT_STATES)}"
            )
        slot_state_val = SLOT_STATES[state_key]

        bprof_key = (build_profile if build_profile is not None else "dev").lower().strip()
        if bprof_key not in BUILD_PROFILES:
            raise BootImageError(
                f"unsupported build_profile {build_profile!r}; expected dev, beta, or prod"
            )
        build_profile_val = BUILD_PROFILES[bprof_key]

        rollback_epoch_val = 0 if rollback_epoch is None else rollback_epoch
        if not (0 <= rollback_epoch_val <= 0xFFFFFFFFFFFFFFFF):
            raise BootImageError(f"rollback_epoch out of uint64 range: {rollback_epoch_val}")
        if not (1 <= boot_strikes_max <= 255):
            raise BootImageError(f"boot_strikes_max out of range: {boot_strikes_max}")
        strikes_max_val = boot_strikes_max

    soc_key = soc.lower().strip()
    if soc_key not in SOC_TABLE:
        raise BootImageError(
            f"unsupported SoC {soc!r}; supported: {', '.join(sorted(SOC_TABLE))}"
        )
    chip_id, canonical_soc, _ = SOC_TABLE[soc_key]

    manifest_offset = _align_up(len(m1n1))
    payload_offset = IMAGE_ALIGNMENT
    compressed = lzma.compress(uefi_fd, format=lzma.FORMAT_XZ, preset=6)

    m1n1_crc32 = binascii.crc32(m1n1) & 0xFFFFFFFF
    payload_crc32 = binascii.crc32(uefi_fd) & 0xFFFFFFFF
    m1n1_sha256 = hashlib.sha256(m1n1).digest()
    payload_sha256 = hashlib.sha256(uefi_fd).digest()

    header_zero_crc = _pack_header_bytes(
        flags=effective_flags,
        chip_id=chip_id,
        soc_name=canonical_soc,
        m1n1_size=len(m1n1),
        payload_offset=payload_offset,
        compressed_size=len(compressed),
        uncompressed_size=len(uefi_fd),
        m1n1_crc32=m1n1_crc32,
        payload_crc32=payload_crc32,
        header_crc32=0,
        m1n1_sha256=m1n1_sha256,
        payload_sha256=payload_sha256,
        explicit_win_flags=effective_win_flags,
    )
    header_crc32 = binascii.crc32(header_zero_crc) & 0xFFFFFFFF
    header = _pack_header_bytes(
        flags=effective_flags,
        chip_id=chip_id,
        soc_name=canonical_soc,
        m1n1_size=len(m1n1),
        payload_offset=payload_offset,
        compressed_size=len(compressed),
        uncompressed_size=len(uefi_fd),
        m1n1_crc32=m1n1_crc32,
        payload_crc32=payload_crc32,
        header_crc32=header_crc32,
        m1n1_sha256=m1n1_sha256,
        payload_sha256=payload_sha256,
        explicit_win_flags=effective_win_flags,
    )
    assert len(header) == MANIFEST_SIZE

    mtp_ext_bytes = b""
    mtp_pad_bytes = b""
    mtp_compressed = b""
    mtp_fw_offset = 0
    mtp_fw_size = 0
    mtp_fw_compressed_size = 0
    mtp_fw_crc32 = 0
    mtp_fw_ext_crc32 = 0
    mtp_fw_sha256 = b""

    if mtp_fw is not None:
        mtp_compressed = lzma.compress(mtp_fw, format=lzma.FORMAT_XZ, preset=6)
        mtp_fw_offset = _align_up(payload_offset + len(compressed))
        mtp_fw_size = len(mtp_fw)
        mtp_fw_compressed_size = len(mtp_compressed)
        mtp_fw_crc32 = binascii.crc32(mtp_fw) & 0xFFFFFFFF
        mtp_fw_sha256 = hashlib.sha256(mtp_fw).digest()

        ext_zero_crc = _pack_mtp_ext_bytes(
            mtp_fw_offset=mtp_fw_offset,
            mtp_fw_size=mtp_fw_size,
            mtp_fw_compressed_size=mtp_fw_compressed_size,
            mtp_fw_crc32=mtp_fw_crc32,
            ext_crc32=0,
            mtp_fw_sha256=mtp_fw_sha256,
        )
        mtp_fw_ext_crc32 = binascii.crc32(ext_zero_crc) & 0xFFFFFFFF
        mtp_ext_bytes = _pack_mtp_ext_bytes(
            mtp_fw_offset=mtp_fw_offset,
            mtp_fw_size=mtp_fw_size,
            mtp_fw_compressed_size=mtp_fw_compressed_size,
            mtp_fw_crc32=mtp_fw_crc32,
            ext_crc32=mtp_fw_ext_crc32,
            mtp_fw_sha256=mtp_fw_sha256,
        )
        assert len(mtp_ext_bytes) == MTP_EXT_SIZE
        mtp_pad_bytes = b"\0" * (mtp_fw_offset - (payload_offset + len(compressed)))

    bgrt_ext_bytes = b""
    bgrt_pad_bytes = b""
    bgrt_compressed = b""
    bgrt_offset = 0
    bgrt_size = 0
    bgrt_compressed_size = 0
    bgrt_crc32 = 0
    bgrt_ext_crc32 = 0
    bgrt_sha256 = b""
    bgrt_width = 0
    bgrt_height = 0

    if bgrt_bmp is not None:
        assert bgrt_info is not None
        bgrt_compressed = lzma.compress(bgrt_bmp, format=lzma.FORMAT_XZ, preset=6)
        prev_rel_end = (
            (mtp_fw_offset + len(mtp_compressed))
            if mtp_fw is not None
            else (payload_offset + len(compressed))
        )
        bgrt_offset = _align_up(prev_rel_end)
        bgrt_size = len(bgrt_bmp)
        bgrt_compressed_size = len(bgrt_compressed)
        bgrt_crc32 = binascii.crc32(bgrt_bmp) & 0xFFFFFFFF
        bgrt_sha256 = hashlib.sha256(bgrt_bmp).digest()
        bgrt_width = bgrt_info.width
        bgrt_height = bgrt_info.height

        bgrt_zero_crc = _pack_bgrt_ext_bytes(
            bgrt_offset=bgrt_offset,
            bgrt_size=bgrt_size,
            bgrt_compressed_size=bgrt_compressed_size,
            bgrt_crc32=bgrt_crc32,
            ext_crc32=0,
            bgrt_sha256=bgrt_sha256,
        )
        bgrt_ext_crc32 = binascii.crc32(bgrt_zero_crc) & 0xFFFFFFFF
        bgrt_ext_bytes = _pack_bgrt_ext_bytes(
            bgrt_offset=bgrt_offset,
            bgrt_size=bgrt_size,
            bgrt_compressed_size=bgrt_compressed_size,
            bgrt_crc32=bgrt_crc32,
            ext_crc32=bgrt_ext_crc32,
            bgrt_sha256=bgrt_sha256,
        )
        assert len(bgrt_ext_bytes) == BGRT_EXT_SIZE
        bgrt_pad_bytes = b"\0" * (bgrt_offset - prev_rel_end)

    asisig_ext_bytes = b""
    sig_alg_val = ASISIG_ALG_NONE
    asisig_ext_crc32 = 0
    signer_pubkey = b""
    signed_manifest_sha256 = b""
    signature = b""

    if has_asisig:
        if ed_seed is not None:
            sig_alg_val = ASISIG_ALG_ED25519
            signer_pubkey = ed25519_public_from_seed(ed_seed)
        else:
            sig_alg_val = ASISIG_ALG_NONE
            signer_pubkey = b"\0" * 32

        asisig_prefix_20 = struct.pack(
            "<8sHHHBBBBH",
            ASISIG_EXT_MAGIC,
            ASISIG_EXT_VERSION,
            ASISIG_EXT_SIZE,
            sig_alg_val,
            ab_slot_val,
            slot_state_val,
            build_profile_val,
            strikes_max_val,
            0,
        )
        signed_manifest_sha256 = _compute_asisig_manifest_digest(
            header,
            mtp_ext_bytes,
            bgrt_ext_bytes,
            asisig_prefix_20,
            rollback_epoch_val,
            signer_pubkey,
        )
        if ed_seed is not None:
            signature = ed25519_sign(ed_seed, ASISIG_DOMAIN + signed_manifest_sha256)
        else:
            signature = b"\0" * 64

        asisig_zero_crc = _pack_asisig_ext_bytes(
            sig_alg=sig_alg_val,
            ab_slot=ab_slot_val,
            slot_state=slot_state_val,
            build_profile=build_profile_val,
            boot_strikes_max=strikes_max_val,
            ext_crc32=0,
            rollback_epoch=rollback_epoch_val,
            signer_pubkey=signer_pubkey,
            signed_manifest_sha256=signed_manifest_sha256,
            signature=signature,
        )
        asisig_ext_crc32 = binascii.crc32(asisig_zero_crc) & 0xFFFFFFFF
        asisig_ext_bytes = _pack_asisig_ext_bytes(
            sig_alg=sig_alg_val,
            ab_slot=ab_slot_val,
            slot_state=slot_state_val,
            build_profile=build_profile_val,
            boot_strikes_max=strikes_max_val,
            ext_crc32=asisig_ext_crc32,
            rollback_epoch=rollback_epoch_val,
            signer_pubkey=signer_pubkey,
            signed_manifest_sha256=signed_manifest_sha256,
            signature=signature,
        )
        assert len(asisig_ext_bytes) == ASISIG_EXT_SIZE

    header_block = header + mtp_ext_bytes + bgrt_ext_bytes + asisig_ext_bytes
    image = b"".join(
        (
            m1n1,
            b"\0" * (manifest_offset - len(m1n1)),
            header_block,
            b"\0" * (payload_offset - len(header_block)),
            compressed,
            mtp_pad_bytes,
            mtp_compressed,
            bgrt_pad_bytes,
            bgrt_compressed,
        )
    )

    manifest = AsiBootManifest(
        manifest_offset=manifest_offset,
        format_version=FORMAT_VERSION,
        header_size=MANIFEST_SIZE,
        flags=effective_flags,
        chip_id=chip_id,
        soc_name=canonical_soc,
        layout_version=LAYOUT_VERSION,
        m1n1_size=len(m1n1),
        payload_offset=payload_offset,
        compressed_size=len(compressed),
        uncompressed_size=len(uefi_fd),
        m1n1_crc32=m1n1_crc32,
        payload_crc32=payload_crc32,
        header_crc32=header_crc32,
        m1n1_sha256=m1n1_sha256,
        payload_sha256=payload_sha256,
        explicit_win_flags=effective_win_flags,
        mtp_fw_offset=mtp_fw_offset,
        mtp_fw_size=mtp_fw_size,
        mtp_fw_compressed_size=mtp_fw_compressed_size,
        mtp_fw_crc32=mtp_fw_crc32,
        mtp_fw_ext_crc32=mtp_fw_ext_crc32,
        mtp_fw_sha256=mtp_fw_sha256,
        bgrt_offset=bgrt_offset,
        bgrt_size=bgrt_size,
        bgrt_compressed_size=bgrt_compressed_size,
        bgrt_crc32=bgrt_crc32,
        bgrt_ext_crc32=bgrt_ext_crc32,
        bgrt_sha256=bgrt_sha256,
        bgrt_width=bgrt_width,
        bgrt_height=bgrt_height,
        has_asisig=has_asisig,
        sig_alg=sig_alg_val if has_asisig else 0,
        ab_slot=ab_slot_val if has_asisig else 0,
        slot_state=slot_state_val if has_asisig else 0,
        build_profile=build_profile_val if has_asisig else 0,
        boot_strikes_max=strikes_max_val if has_asisig else 0,
        asisig_ext_crc32=asisig_ext_crc32,
        rollback_epoch=rollback_epoch_val if has_asisig else 0,
        signer_pubkey=signer_pubkey,
        signed_manifest_sha256=signed_manifest_sha256,
        signature=signature,
    )
    return image, manifest


def _find_manifest_offsets(image: bytes) -> list[int]:
    return [
        off
        for off in range(0, len(image) - len(IMAGE_MAGIC) + 1, IMAGE_ALIGNMENT)
        if image.startswith(IMAGE_MAGIC, off)
    ]


def verify_and_unpack_full(
    image: bytes,
    *,
    verify_ed25519_pubkey: bytes | Path | None = None,
    min_rollback_epoch: int | None = None,
) -> tuple[AsiBootManifest, bytes, bytes, bytes | None, bytes | None]:
    """Fully verify an ASIBOOT0 image (structure, CRC32s, SHA256s, MTP FW, BGRT BMP, ASISIG00) and unpack."""
    offsets = _find_manifest_offsets(image)
    if not offsets:
        raise BootImageError("ASIBOOT0 manifest header not found at any 16 KiB boundary")
    if len(offsets) != 1:
        raise BootImageError(f"found {len(offsets)} ASIBOOT0 manifests; expected exactly 1")

    manifest_offset = offsets[0]
    if len(image) - manifest_offset < MANIFEST_SIZE:
        raise BootImageError("ASIBOOT0 manifest header is truncated")

    (
        magic,
        format_version,
        header_size,
        flags,
        chip_id,
        soc_raw,
        layout_version,
        m1n1_size,
        payload_offset,
        compressed_size,
        uncompressed_size,
        m1n1_crc32,
        payload_crc32,
        header_crc32,
        reserved,
        m1n1_sha256,
        payload_sha256,
        explicit_win_flags,
    ) = _MANIFEST.unpack_from(image, manifest_offset)

    if magic != IMAGE_MAGIC:
        raise BootImageError(f"invalid magic {magic!r}")
    if format_version != FORMAT_VERSION:
        raise BootImageError(f"unsupported format version {format_version}")
    if header_size != MANIFEST_SIZE:
        raise BootImageError(f"invalid header size {header_size} (expected {MANIFEST_SIZE})")
    if layout_version != LAYOUT_VERSION:
        raise BootImageError(f"unsupported layout version {layout_version}")
    if reserved != 0:
        raise BootImageError("non-zero reserved field in manifest header")

    try:
        soc_name = soc_raw.split(b"\0", 1)[0].decode("ascii")
    except UnicodeDecodeError as exc:
        raise BootImageError("invalid ASCII in soc_name") from exc

    expected_soc_raw = soc_name.encode("ascii") + b"\0" * (16 - len(soc_name))
    if soc_raw != expected_soc_raw:
        raise BootImageError("non-zero trailing bytes after NUL in soc_name")

    if soc_name not in SOC_TABLE or SOC_TABLE[soc_name][0] != chip_id:
        raise BootImageError(f"SoC metadata mismatch: soc={soc_name!r}, chip_id={chip_id:#x}")

    # Verify manifest header CRC32 directly over raw header bytes with header_crc32 zeroed
    raw_hdr = bytearray(image[manifest_offset : manifest_offset + MANIFEST_SIZE])
    raw_hdr[_HEADER_CRC32_OFFSET : _HEADER_CRC32_OFFSET + 4] = b"\0\0\0\0"
    actual_hdr_crc32 = binascii.crc32(raw_hdr) & 0xFFFFFFFF
    if actual_hdr_crc32 != header_crc32:
        raise BootImageError(
            f"manifest header CRC32 mismatch: got {actual_hdr_crc32:#010x}, "
            f"expected {header_crc32:#010x}"
        )

    # Verify m1n1 bounds, zero-padding, CRC32, and SHA256
    if m1n1_size == 0 or _align_up(m1n1_size) != manifest_offset:
        raise BootImageError(
            f"m1n1_size {m1n1_size} inconsistent with manifest_offset {manifest_offset:#x}"
        )
    if any(image[m1n1_size:manifest_offset]):
        raise BootImageError("non-zero padding bytes between m1n1 and ASIBOOT0 manifest")

    m1n1 = image[:m1n1_size]
    actual_m1n1_crc = binascii.crc32(m1n1) & 0xFFFFFFFF
    if actual_m1n1_crc != m1n1_crc32:
        raise BootImageError(
            f"m1n1 CRC32 mismatch: got {actual_m1n1_crc:#010x}, expected {m1n1_crc32:#010x}"
        )
    actual_m1n1_sha = hashlib.sha256(m1n1).digest()
    if actual_m1n1_sha != m1n1_sha256:
        raise BootImageError("m1n1 SHA256 digest mismatch")

    # Verify payload bounds & optional MTPFW000 extension header
    if payload_offset < header_size or (payload_offset % IMAGE_ALIGNMENT) != 0:
        raise BootImageError(f"payload_offset {payload_offset:#x} is not 16 KiB aligned")
    if compressed_size == 0 or uncompressed_size == 0:
        raise BootImageError("payload size is zero")

    has_mtp_fw = bool(flags & FLAG_MTP_FW)
    if (flags & FLAG_MTP_XZ) and not has_mtp_fw:
        raise BootImageError("FLAG_MTP_XZ set without FLAG_MTP_FW")

    has_bgrt_bmp = bool(flags & FLAG_BGRT_BMP)
    if (flags & FLAG_BGRT_XZ) and not has_bgrt_bmp:
        raise BootImageError("FLAG_BGRT_XZ set without FLAG_BGRT_BMP")

    has_ed25519_sig = bool(flags & FLAG_ED25519_SIG)
    has_asisig = bool(flags & (FLAG_ED25519_SIG | FLAG_AB_SLOT_META))

    expected_pubkey: bytes | None = None
    if verify_ed25519_pubkey is not None:
        expected_pubkey = load_ed25519_public_key(verify_ed25519_pubkey)
        if not has_ed25519_sig:
            raise BootImageError("image is not Ed25519-signed (FLAG_ED25519_SIG not set)")

    mtp_fw_offset = 0
    mtp_fw_size = 0
    mtp_fw_compressed_size = 0
    mtp_fw_crc32 = 0
    mtp_fw_ext_crc32 = 0
    mtp_fw_sha256 = b""
    mtp_fw_data: bytes | None = None
    raw_mtp_ext_bytes = b""

    bgrt_offset = 0
    bgrt_size = 0
    bgrt_compressed_size = 0
    bgrt_crc32 = 0
    bgrt_ext_crc32 = 0
    bgrt_sha256 = b""
    bgrt_width = 0
    bgrt_height = 0
    bgrt_bmp_data: bytes | None = None
    raw_bgrt_ext_bytes = b""

    sig_alg = 0
    ab_slot = 0
    slot_state = 0
    build_profile = 0
    boot_strikes_max = 0
    asisig_ext_crc32 = 0
    rollback_epoch = 0
    signer_pubkey = b""
    signed_manifest_sha256 = b""
    signature = b""

    header_end = manifest_offset + header_size
    payload_start = manifest_offset + payload_offset
    payload_end = payload_start + compressed_size

    if has_mtp_fw:
        if payload_offset < header_size + MTP_EXT_SIZE:
            raise BootImageError("payload_offset too small for MTPFW000 extension header")
        if len(image) < header_end + MTP_EXT_SIZE:
            raise BootImageError("MTPFW000 extension header is truncated")
        (
            mtp_magic,
            mtp_fw_offset,
            mtp_fw_size,
            mtp_fw_compressed_size,
            mtp_fw_crc32,
            mtp_fw_ext_crc32,
            mtp_fw_sha256,
        ) = _MTP_EXT.unpack_from(image, header_end)
        if mtp_magic != MTP_EXT_MAGIC:
            raise BootImageError(f"invalid MTPFW extension magic {mtp_magic!r}")
        raw_mtp_ext_bytes = image[header_end : header_end + MTP_EXT_SIZE]
        raw_ext = bytearray(raw_mtp_ext_bytes)
        raw_ext[_MTP_EXT_CRC32_OFFSET : _MTP_EXT_CRC32_OFFSET + 4] = b"\0\0\0\0"
        actual_ext_crc = binascii.crc32(raw_ext) & 0xFFFFFFFF
        if actual_ext_crc != mtp_fw_ext_crc32:
            raise BootImageError(
                f"MTPFW extension CRC32 mismatch: got {actual_ext_crc:#010x}, "
                f"expected {mtp_fw_ext_crc32:#010x}"
            )
        header_end += MTP_EXT_SIZE

    if has_bgrt_bmp:
        if payload_offset < (header_end - manifest_offset) + BGRT_EXT_SIZE:
            raise BootImageError("payload_offset too small for BGRTBMP0 extension header")
        if len(image) < header_end + BGRT_EXT_SIZE:
            raise BootImageError("BGRTBMP0 extension header is truncated")
        (
            bgrt_magic,
            bgrt_offset,
            bgrt_size,
            bgrt_compressed_size,
            bgrt_crc32,
            bgrt_ext_crc32,
            bgrt_sha256,
        ) = _BGRT_EXT.unpack_from(image, header_end)
        if bgrt_magic != BGRT_EXT_MAGIC:
            raise BootImageError(f"invalid BGRTBMP extension magic {bgrt_magic!r}")
        raw_bgrt_ext_bytes = image[header_end : header_end + BGRT_EXT_SIZE]
        raw_bext = bytearray(raw_bgrt_ext_bytes)
        raw_bext[_BGRT_EXT_CRC32_OFFSET : _BGRT_EXT_CRC32_OFFSET + 4] = b"\0\0\0\0"
        actual_bext_crc = binascii.crc32(raw_bext) & 0xFFFFFFFF
        if actual_bext_crc != bgrt_ext_crc32:
            raise BootImageError(
                f"BGRTBMP extension CRC32 mismatch: got {actual_bext_crc:#010x}, "
                f"expected {bgrt_ext_crc32:#010x}"
            )
        header_end += BGRT_EXT_SIZE

    if has_asisig:
        if payload_offset < (header_end - manifest_offset) + ASISIG_EXT_SIZE:
            raise BootImageError("payload_offset too small for ASISIG00 extension header")
        if len(image) < header_end + ASISIG_EXT_SIZE:
            raise BootImageError("ASISIG00 extension header is truncated")
        raw_asisig = image[header_end : header_end + ASISIG_EXT_SIZE]
        (
            sig_magic,
            sig_ver,
            sig_hdr_sz,
            sig_alg,
            ab_slot,
            slot_state,
            build_profile,
            boot_strikes_max,
            sig_rsv0,
            asisig_ext_crc32,
            rollback_epoch,
            signer_pubkey,
            signed_manifest_sha256,
            signature,
        ) = _ASISIG_EXT.unpack_from(raw_asisig, 0)
        if sig_magic != ASISIG_EXT_MAGIC:
            raise BootImageError(f"invalid ASISIG00 extension magic {sig_magic!r}")
        if sig_ver != ASISIG_EXT_VERSION:
            raise BootImageError(f"unsupported ASISIG00 version {sig_ver}")
        if sig_hdr_sz != ASISIG_EXT_SIZE:
            raise BootImageError(
                f"invalid ASISIG00 header size {sig_hdr_sz} (expected {ASISIG_EXT_SIZE})"
            )
        if sig_rsv0 != 0:
            raise BootImageError("non-zero reserved field in ASISIG00 extension header")
        if ab_slot not in AB_SLOT_NAMES:
            raise BootImageError(f"invalid ASISIG00 ab_slot {ab_slot}")
        if slot_state not in SLOT_STATE_NAMES:
            raise BootImageError(f"invalid ASISIG00 slot_state {slot_state}")
        if build_profile not in BUILD_PROFILE_NAMES:
            raise BootImageError(f"invalid ASISIG00 build_profile {build_profile}")

        raw_sig_zero = bytearray(raw_asisig)
        raw_sig_zero[_ASISIG_EXT_CRC32_OFFSET : _ASISIG_EXT_CRC32_OFFSET + 4] = b"\0\0\0\0"
        actual_sig_crc = binascii.crc32(raw_sig_zero) & 0xFFFFFFFF
        if actual_sig_crc != asisig_ext_crc32:
            raise BootImageError(
                f"ASISIG00 extension CRC32 mismatch: got {actual_sig_crc:#010x}, "
                f"expected {asisig_ext_crc32:#010x}"
            )

        raw_manifest_bytes = image[manifest_offset : manifest_offset + MANIFEST_SIZE]
        expected_digest = _compute_asisig_manifest_digest(
            raw_manifest_bytes,
            raw_mtp_ext_bytes,
            raw_bgrt_ext_bytes,
            raw_asisig[:20],
            rollback_epoch,
            signer_pubkey,
        )
        if expected_digest != signed_manifest_sha256:
            raise BootImageError("ASISIG00 signed manifest SHA256 digest mismatch")

        if min_rollback_epoch is not None and rollback_epoch < min_rollback_epoch:
            raise BootImageError(
                f"ASISIG00 rollback_epoch {rollback_epoch} rejected (< min_rollback_epoch {min_rollback_epoch})"
            )

        if has_ed25519_sig:
            if sig_alg != ASISIG_ALG_ED25519:
                raise BootImageError(
                    f"unsupported ASISIG00 sig_alg {sig_alg} (expected {ASISIG_ALG_ED25519})"
                )
            if expected_pubkey is not None and signer_pubkey != expected_pubkey:
                raise BootImageError("ASISIG00 signer public key does not match trusted --verify-ed25519 key")
            if not ed25519_verify(signer_pubkey, ASISIG_DOMAIN + signed_manifest_sha256, signature):
                raise BootImageError("ASISIG00 Ed25519 signature verification failed")
        else:
            if sig_alg != ASISIG_ALG_NONE:
                raise BootImageError(
                    f"unexpected ASISIG00 sig_alg {sig_alg} without FLAG_ED25519_SIG"
                )
        header_end += ASISIG_EXT_SIZE
    elif min_rollback_epoch is not None:
        raise BootImageError("min_rollback_epoch specified but image has no ASISIG00 extension")

    if payload_start > len(image) or payload_end > len(image) or (
        not has_mtp_fw and not has_bgrt_bmp and payload_end != len(image)
    ):
        raise BootImageError(
            f"payload bounds [{payload_start:#x}, {payload_end:#x}) do not match image size "
            f"{len(image):#x}"
        )
    if any(image[header_end:payload_start]):
        raise BootImageError("non-zero padding bytes between manifest header and payload")

    try:
        decomp = lzma.LZMADecompressor(format=lzma.FORMAT_XZ)
        uefi_fd = decomp.decompress(
            image[payload_start:payload_end], max_length=uncompressed_size + 1
        )
        if not decomp.eof:
            raise BootImageError("XZ payload exceeds declared uncompressed_size or is truncated")
        if decomp.unused_data:
            raise BootImageError("trailing unverified bytes after XZ payload stream")
    except lzma.LZMAError as exc:
        raise BootImageError(f"XZ payload decompression failed: {exc}") from exc

    if len(uefi_fd) != uncompressed_size:
        raise BootImageError(
            f"uncompressed UEFI FD size mismatch: got {len(uefi_fd)}, expected {uncompressed_size}"
        )

    actual_payload_crc = binascii.crc32(uefi_fd) & 0xFFFFFFFF
    if actual_payload_crc != payload_crc32:
        raise BootImageError(
            f"UEFI FD CRC32 mismatch: got {actual_payload_crc:#010x}, expected {payload_crc32:#010x}"
        )
    actual_payload_sha = hashlib.sha256(uefi_fd).digest()
    if actual_payload_sha != payload_sha256:
        raise BootImageError("UEFI FD SHA256 digest mismatch")

    if has_mtp_fw:
        if (
            mtp_fw_offset < payload_offset + compressed_size
            or (mtp_fw_offset % IMAGE_ALIGNMENT) != 0
        ):
            raise BootImageError(
                f"mtp_fw_offset {mtp_fw_offset:#x} invalid or not 16 KiB aligned"
            )
        if mtp_fw_size == 0 or mtp_fw_compressed_size == 0:
            raise BootImageError("MTP firmware size is zero")
        mtp_start = manifest_offset + mtp_fw_offset
        mtp_end = mtp_start + mtp_fw_compressed_size
        if (
            mtp_start < payload_end
            or mtp_start > len(image)
            or mtp_end > len(image)
            or (not has_bgrt_bmp and mtp_end != len(image))
        ):
            raise BootImageError(
                f"MTP firmware bounds [{mtp_start:#x}, {mtp_end:#x}) do not match image size "
                f"{len(image):#x}"
            )
        if any(image[payload_end:mtp_start]):
            raise BootImageError("non-zero padding bytes between UEFI payload and MTP firmware")

        raw_mtp_blob = image[mtp_start:mtp_end]
        if flags & FLAG_MTP_XZ:
            try:
                mdecomp = lzma.LZMADecompressor(format=lzma.FORMAT_XZ)
                mtp_fw_data = mdecomp.decompress(raw_mtp_blob, max_length=mtp_fw_size + 1)
                if not mdecomp.eof:
                    raise BootImageError(
                        "XZ MTP firmware exceeds declared mtp_fw_size or is truncated"
                    )
                if mdecomp.unused_data:
                    raise BootImageError("trailing unverified bytes after XZ MTP firmware stream")
            except lzma.LZMAError as exc:
                raise BootImageError(f"XZ MTP firmware decompression failed: {exc}") from exc
        else:
            if mtp_fw_compressed_size != mtp_fw_size:
                raise BootImageError("raw MTP firmware size mismatch")
            mtp_fw_data = raw_mtp_blob

        if len(mtp_fw_data) != mtp_fw_size:
            raise BootImageError(
                f"uncompressed MTP firmware size mismatch: got {len(mtp_fw_data)}, "
                f"expected {mtp_fw_size}"
            )
        actual_mtp_crc = binascii.crc32(mtp_fw_data) & 0xFFFFFFFF
        if actual_mtp_crc != mtp_fw_crc32:
            raise BootImageError(
                f"MTP firmware CRC32 mismatch: got {actual_mtp_crc:#010x}, "
                f"expected {mtp_fw_crc32:#010x}"
            )
        actual_mtp_sha = hashlib.sha256(mtp_fw_data).digest()
        if actual_mtp_sha != mtp_fw_sha256:
            raise BootImageError("MTP firmware SHA256 digest mismatch")

    if has_bgrt_bmp:
        prev_rel_end = (
            (mtp_fw_offset + mtp_fw_compressed_size)
            if has_mtp_fw
            else (payload_offset + compressed_size)
        )
        prev_abs_end = manifest_offset + prev_rel_end
        if bgrt_offset < prev_rel_end or (bgrt_offset % IMAGE_ALIGNMENT) != 0:
            raise BootImageError(
                f"bgrt_offset {bgrt_offset:#x} invalid or not 16 KiB aligned"
            )
        if bgrt_size == 0 or bgrt_size > BGRT_BMP_MAX_SIZE or bgrt_compressed_size == 0:
            raise BootImageError(
                f"BGRT BMP size out of bounds (size={bgrt_size}, comp={bgrt_compressed_size})"
            )
        bgrt_start = manifest_offset + bgrt_offset
        bgrt_end = bgrt_start + bgrt_compressed_size
        if bgrt_start < prev_abs_end or bgrt_start > len(image) or bgrt_end != len(image):
            raise BootImageError(
                f"BGRT BMP bounds [{bgrt_start:#x}, {bgrt_end:#x}) do not match image size "
                f"{len(image):#x}"
            )
        if any(image[prev_abs_end:bgrt_start]):
            raise BootImageError("non-zero padding bytes before BGRT BMP payload")

        raw_bgrt_blob = image[bgrt_start:bgrt_end]
        if flags & FLAG_BGRT_XZ:
            try:
                bdecomp = lzma.LZMADecompressor(format=lzma.FORMAT_XZ)
                bgrt_bmp_data = bdecomp.decompress(raw_bgrt_blob, max_length=bgrt_size + 1)
                if not bdecomp.eof:
                    raise BootImageError(
                        "XZ BGRT BMP exceeds declared bgrt_size or is truncated"
                    )
                if bdecomp.unused_data:
                    raise BootImageError("trailing unverified bytes after XZ BGRT BMP stream")
            except lzma.LZMAError as exc:
                raise BootImageError(f"XZ BGRT BMP decompression failed: {exc}") from exc
        else:
            if bgrt_compressed_size != bgrt_size:
                raise BootImageError("raw BGRT BMP size mismatch")
            bgrt_bmp_data = raw_bgrt_blob

        if len(bgrt_bmp_data) != bgrt_size:
            raise BootImageError(
                f"uncompressed BGRT BMP size mismatch: got {len(bgrt_bmp_data)}, "
                f"expected {bgrt_size}"
            )
        actual_bgrt_crc = binascii.crc32(bgrt_bmp_data) & 0xFFFFFFFF
        if actual_bgrt_crc != bgrt_crc32:
            raise BootImageError(
                f"BGRT BMP CRC32 mismatch: got {actual_bgrt_crc:#010x}, expected {bgrt_crc32:#010x}"
            )
        actual_bgrt_sha = hashlib.sha256(bgrt_bmp_data).digest()
        if actual_bgrt_sha != bgrt_sha256:
            raise BootImageError("BGRT BMP SHA256 digest mismatch")

        bgrt_info = validate_bgrt_bmp(bgrt_bmp_data)
        bgrt_width = bgrt_info.width
        bgrt_height = bgrt_info.height

    manifest = AsiBootManifest(
        manifest_offset=manifest_offset,
        format_version=format_version,
        header_size=header_size,
        flags=flags,
        chip_id=chip_id,
        soc_name=soc_name,
        layout_version=layout_version,
        m1n1_size=m1n1_size,
        payload_offset=payload_offset,
        compressed_size=compressed_size,
        uncompressed_size=uncompressed_size,
        m1n1_crc32=m1n1_crc32,
        payload_crc32=payload_crc32,
        header_crc32=header_crc32,
        m1n1_sha256=m1n1_sha256,
        payload_sha256=payload_sha256,
        explicit_win_flags=explicit_win_flags,
        mtp_fw_offset=mtp_fw_offset,
        mtp_fw_size=mtp_fw_size,
        mtp_fw_compressed_size=mtp_fw_compressed_size,
        mtp_fw_crc32=mtp_fw_crc32,
        mtp_fw_ext_crc32=mtp_fw_ext_crc32,
        mtp_fw_sha256=mtp_fw_sha256,
        bgrt_offset=bgrt_offset,
        bgrt_size=bgrt_size,
        bgrt_compressed_size=bgrt_compressed_size,
        bgrt_crc32=bgrt_crc32,
        bgrt_ext_crc32=bgrt_ext_crc32,
        bgrt_sha256=bgrt_sha256,
        bgrt_width=bgrt_width,
        bgrt_height=bgrt_height,
        has_asisig=has_asisig,
        sig_alg=sig_alg,
        ab_slot=ab_slot,
        slot_state=slot_state,
        build_profile=build_profile,
        boot_strikes_max=boot_strikes_max,
        asisig_ext_crc32=asisig_ext_crc32,
        rollback_epoch=rollback_epoch,
        signer_pubkey=signer_pubkey,
        signed_manifest_sha256=signed_manifest_sha256,
        signature=signature,
    )
    return manifest, m1n1, uefi_fd, mtp_fw_data, bgrt_bmp_data


def verify_and_unpack_all(image: bytes) -> tuple[AsiBootManifest, bytes, bytes, bytes | None]:
    """Fully verify an ASIBOOT0 image (structure, CRC32s, SHA256s, optional MTP FW) and unpack."""
    manifest, m1n1, uefi_fd, mtp_fw_data, _ = verify_and_unpack_full(image)
    return manifest, m1n1, uefi_fd, mtp_fw_data


def verify_and_unpack(image: bytes) -> tuple[AsiBootManifest, bytes, bytes]:
    """Fully verify an ASIBOOT0 image (structure, CRC32s, SHA256s) and unpack (manifest, m1n1, uefi)."""
    manifest, m1n1, uefi_fd, _, _ = verify_and_unpack_full(image)
    return manifest, m1n1, uefi_fd


def _print_manifest(path: Path, total_size: int, m: AsiBootManifest) -> None:
    ratio = (100.0 * m.compressed_size / m.uncompressed_size) if m.uncompressed_size else 0.0
    pa_bits = SOC_TABLE[m.soc_name][2]
    print(f"ASIBOOT0 VERIFIED: {path}")
    print(f"  Total image size : {total_size:,} bytes ({total_size / (1024 * 1024):.2f} MiB)")
    print(f"  SoC / Chip ID    : {m.soc_name} (0x{m.chip_id:04x}, {pa_bits}-bit PA)")
    print(f"  Format / Layout  : v{m.format_version} / layout v{m.layout_version} (hdr {m.header_size} B)")
    print(f"  Flags            : 0x{m.flags:08x}")
    if m.explicit_win_flags:
        print(f"  Win flags (EL2)  : 0x{m.explicit_win_flags:016x}")
    print(f"  Manifest offset  : 0x{m.manifest_offset:08x} (16 KiB aligned)")
    print(f"  Header CRC32     : 0x{m.header_crc32:08x}")
    print(
        f"  m1n1.bin         : {m.m1n1_size:,} bytes | CRC32=0x{m.m1n1_crc32:08x} | "
        f"SHA256={m.m1n1_sha256.hex()}"
    )
    print(
        f"  UEFI .fd         : {m.uncompressed_size:,} bytes -> {m.compressed_size:,} bytes XZ "
        f"({ratio:.1f}%) | CRC32=0x{m.payload_crc32:08x}"
    )
    print(f"  UEFI .fd SHA256  : {m.payload_sha256.hex()}")
    if m.mtp_fw_size:
        mratio = 100.0 * m.mtp_fw_compressed_size / m.mtp_fw_size
        print(
            f"  MTP firmware     : {m.mtp_fw_size:,} bytes -> {m.mtp_fw_compressed_size:,} bytes XZ "
            f"({mratio:.1f}%) @ +0x{m.mtp_fw_offset:x} | CRC32=0x{m.mtp_fw_crc32:08x}"
        )
        print(f"  MTP fw SHA256    : {m.mtp_fw_sha256.hex()}")
    if m.bgrt_size:
        bratio = 100.0 * m.bgrt_compressed_size / m.bgrt_size
        benc = "XZ" if (m.flags & FLAG_BGRT_XZ) else "RAW"
        print(
            f"  BGRT boot logo   : {m.bgrt_width}x{m.bgrt_height} 24-bit BMP, "
            f"{m.bgrt_size:,} bytes -> {m.bgrt_compressed_size:,} bytes {benc} "
            f"({bratio:.1f}%) @ +0x{m.bgrt_offset:x} | CRC32=0x{m.bgrt_crc32:08x}"
        )
        print(f"  BGRT BMP SHA256  : {m.bgrt_sha256.hex()}")
    if m.has_asisig:
        slot_str = AB_SLOT_NAMES.get(m.ab_slot, str(m.ab_slot)).upper()
        state_str = SLOT_STATE_NAMES.get(m.slot_state, str(m.slot_state))
        prof_str = BUILD_PROFILE_NAMES.get(m.build_profile, str(m.build_profile))
        alg_str = "Ed25519" if m.sig_alg == ASISIG_ALG_ED25519 else "UNSIGNED"
        print(
            f"  ASISIG00 A/B     : slot={slot_str} ({state_str}) | profile={prof_str} | "
            f"rollback_epoch={m.rollback_epoch} | max_strikes={m.boot_strikes_max} | "
            f"sig={alg_str}"
        )
        if m.sig_alg == ASISIG_ALG_ED25519:
            print(f"  Signer PubKey    : {m.signer_pubkey.hex()}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Pack, inspect, or verify a standalone ASIBOOT0 "
            "(m1n1 + UEFI FD + optional MTP FW / BGRT BMP / ASISIG00) boot image."
        )
    )
    parser.add_argument("--m1n1", type=Path, help="Input raw m1n1.bin path")
    parser.add_argument("--uefi", type=Path, help="Input UEFI .fd firmware path")
    parser.add_argument(
        "--mtp-fw",
        type=Path,
        default=None,
        help="Optional input MTP trackpad firmware blob (e.g. tpmtfw-j413.bin)",
    )
    parser.add_argument(
        "--bgrt-bmp",
        type=Path,
        default=None,
        help="Optional input 24-bit uncompressed bottom-up BMP logo for ACPI 6.5 BGRT",
    )
    parser.add_argument(
        "--soc",
        choices=sorted(SOC_TABLE.keys()),
        help="Target Apple Silicon SoC identifier",
    )
    parser.add_argument("--output", "-o", type=Path, help="Output boot.bin file path")
    parser.add_argument(
        "--flags",
        type=lambda s: int(s, 0),
        default=DEFAULT_FLAGS,
        help=f"Manifest flags bitmask (default: {DEFAULT_FLAGS:#x})",
    )
    parser.add_argument(
        "--win-flags",
        type=lambda s: int(s, 0),
        default=0,
        help="Optional explicit 64-bit hv_win_init() flags bitmask (including AWFL [20:16] & TSO)",
    )
    parser.add_argument(
        "--profile",
        choices=list(BOOT_PROFILES.keys()),
        default=None,
        help="Named Wave 11-13 boot flag profile (sets canonical 64-bit explicit_win_flags)",
    )
    parser.add_argument(
        "--sign-ed25519",
        type=Path,
        default=None,
        help="Optional Ed25519 private key (PKCS#8 PEM, 32B raw, or 64-char hex) to emit signed ASISIG00",
    )
    parser.add_argument(
        "--verify-ed25519",
        type=Path,
        default=None,
        help="Optional trusted Ed25519 public key (SPKI PEM, 32B raw, or 64-char hex) for ASISIG00 verification",
    )
    parser.add_argument(
        "--ab-slot",
        choices=list(AB_SLOTS.keys()),
        default=None,
        help="A/B boot slot identifier for ASISIG00 metadata (a or b)",
    )
    parser.add_argument(
        "--slot-state",
        choices=["active", "trial", "confirmed"],
        default=None,
        help="A/B boot slot state for ASISIG00 metadata (active, trial, or confirmed)",
    )
    parser.add_argument(
        "--rollback-epoch",
        type=lambda s: int(s, 0),
        default=None,
        help="Monotonic anti-rollback epoch N stored in ASISIG00",
    )
    parser.add_argument(
        "--min-rollback-epoch",
        type=lambda s: int(s, 0),
        default=None,
        help="Minimum acceptable rollback_epoch when verifying/inspecting an image",
    )
    parser.add_argument(
        "--build-profile",
        choices=list(BUILD_PROFILES.keys()),
        default=None,
        help="Security build profile stored in ASISIG00 (dev, beta, or prod)",
    )
    parser.add_argument(
        "--verify",
        nargs="?",
        const="__SELF__",
        default=None,
        help="Verify packed image (with --output) or verify an existing boot.bin path",
    )
    parser.add_argument(
        "--inspect",
        nargs="?",
        const="__SELF__",
        default=None,
        help="Inspect and verify an existing boot.bin path (or packed image with --output)",
    )
    parser.add_argument("--extract-m1n1", type=Path, help="Optional output path to unpack m1n1.bin")
    parser.add_argument("--extract-uefi", type=Path, help="Optional output path to unpack UEFI .fd")
    parser.add_argument(
        "--extract-mtp-fw",
        type=Path,
        help="Optional output path to unpack embedded MTP trackpad firmware",
    )
    parser.add_argument(
        "--extract-bgrt-bmp",
        type=Path,
        help="Optional output path to unpack embedded BGRT boot logo BMP",
    )
    args = parser.parse_args(argv)

    try:
        if (
            args.verify
            and args.inspect
            and args.verify != "__SELF__"
            and args.inspect != "__SELF__"
            and Path(args.verify) != Path(args.inspect)
        ):
            raise BootImageError(
                f"conflicting paths for --verify ({args.verify}) and --inspect ({args.inspect})"
            )

        inspect_target = args.inspect if args.inspect is not None else args.verify

        # Standalone verify / inspect mode: --verify <path> or --inspect <path> without packing
        if inspect_target and inspect_target != "__SELF__" and not args.output:
            img_path = Path(inspect_target)
            _assert_safe_regular_path(img_path, "inspect input")
            raw = img_path.read_bytes()
            manifest, m1n1, uefi_fd, mtp_fw, bgrt_bmp = verify_and_unpack_full(
                raw,
                verify_ed25519_pubkey=args.verify_ed25519,
                min_rollback_epoch=args.min_rollback_epoch,
            )
            _print_manifest(img_path, len(raw), manifest)
            if args.extract_m1n1:
                _assert_safe_regular_path(args.extract_m1n1, "extract-m1n1")
                args.extract_m1n1.write_bytes(m1n1)
            if args.extract_uefi:
                _assert_safe_regular_path(args.extract_uefi, "extract-uefi")
                args.extract_uefi.write_bytes(uefi_fd)
            if args.extract_mtp_fw:
                if mtp_fw is None:
                    raise BootImageError("image does not contain embedded MTP firmware")
                _assert_safe_regular_path(args.extract_mtp_fw, "extract-mtp-fw")
                args.extract_mtp_fw.write_bytes(mtp_fw)
            if args.extract_bgrt_bmp:
                if bgrt_bmp is None:
                    raise BootImageError("image does not contain embedded BGRT BMP logo")
                _assert_safe_regular_path(args.extract_bgrt_bmp, "extract-bgrt-bmp")
                args.extract_bgrt_bmp.write_bytes(bgrt_bmp)
            return 0

        # Pack mode
        if not (args.m1n1 and args.uefi and args.soc and args.output):
            parser.error(
                "packing requires --m1n1, --uefi, --soc, and --output "
                "(or use --inspect / --verify <boot.bin> to inspect an existing image)"
            )

        _assert_safe_regular_path(args.m1n1, "m1n1")
        _assert_safe_regular_path(args.uefi, "uefi")
        _assert_safe_regular_path(args.output, "output")

        m1n1_bytes = args.m1n1.read_bytes()
        uefi_bytes = args.uefi.read_bytes()
        mtp_fw_bytes: bytes | None = None
        if args.mtp_fw is not None:
            _assert_safe_regular_path(args.mtp_fw, "mtp-fw")
            mtp_fw_bytes = args.mtp_fw.read_bytes()
        bgrt_bmp_bytes: bytes | None = None
        if args.bgrt_bmp is not None:
            _assert_safe_regular_path(args.bgrt_bmp, "bgrt-bmp")
            bgrt_bmp_bytes = args.bgrt_bmp.read_bytes()

        ed25519_seed: bytes | None = None
        if args.sign_ed25519 is not None:
            ed25519_seed = load_ed25519_private_seed(args.sign_ed25519)

        image, manifest = pack_boot_image(
            m1n1_bytes,
            uefi_bytes,
            args.soc,
            flags=args.flags,
            win_flags=args.win_flags,
            profile=args.profile,
            mtp_fw=mtp_fw_bytes,
            bgrt_bmp=bgrt_bmp_bytes,
            ed25519_privkey=ed25519_seed,
            ab_slot=args.ab_slot,
            slot_state=args.slot_state,
            rollback_epoch=args.rollback_epoch,
            build_profile=args.build_profile,
        )
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(image)

        # Always run post-write integrity verification when --verify, --inspect, or --verify-ed25519 is requested
        if inspect_target is not None or args.verify_ed25519 is not None:
            verify_path = (
                args.output
                if (inspect_target is None or inspect_target == "__SELF__")
                else Path(inspect_target)
            )
            _assert_safe_regular_path(verify_path, "verify")
            readback = verify_path.read_bytes()
            v_manifest, v_m1n1, v_uefi, v_mtp_fw, v_bgrt_bmp = verify_and_unpack_full(
                readback,
                verify_ed25519_pubkey=args.verify_ed25519,
                min_rollback_epoch=args.min_rollback_epoch,
            )
            if (
                v_m1n1 != m1n1_bytes
                or v_uefi != uefi_bytes
                or v_mtp_fw != mtp_fw_bytes
                or v_bgrt_bmp != bgrt_bmp_bytes
            ):
                raise BootImageError("round-trip byte comparison failed after write")
            _print_manifest(verify_path, len(readback), v_manifest)
        else:
            _print_manifest(args.output, len(image), manifest)

        return 0
    except BootImageError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

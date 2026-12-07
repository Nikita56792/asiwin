#!/usr/bin/env python3
"""Pack and verify standalone ASIBOOT0 (m1n1 + UEFI FD + SoC metadata) boot images.

Layout (16 KiB aligned, modeled on windows-on-m1/standalone_image.py):
  [0 .. m1n1_size)                     Raw m1n1.bin
  [m1n1_size .. manifest_offset)       Zero padding to 16 KiB (0x4000) boundary
  [manifest_offset .. +160)            ASIBOOT0 manifest header (CRC32 + SHA256 + explicit_win_flags)
  [+160 .. +232)                       Optional 72-byte MTPFW000 extension header (iff FLAG_MTP_FW)
  [+160/+232 .. manifest_offset+0x4000)Zero padding to 16 KiB boundary
  [manifest_offset + 0x4000 .. +comp)  XZ-compressed UEFI .fd payload
  [+comp .. mtp_start)                 Optional zero padding to 16 KiB boundary (iff FLAG_MTP_FW)
  [mtp_start .. EOF)                   Optional XZ-compressed MTP trackpad firmware (iff FLAG_MTP_FW)

Strictly file-to-file: refuses block/character devices and any /dev/ path.
"""

from __future__ import annotations

import argparse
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

# Manifest feature flags
FLAG_DISPLAY_PHYSICAL = 1 << 0
FLAG_DISPLAY_VIRTUAL = 1 << 1
FLAG_DEBUG_UART = 1 << 2
FLAG_VMID1_ISOLATION = 1 << 8
FLAG_PCIE_HANDOFF = 1 << 9
FLAG_XHCI_HANDOFF = 1 << 10
FLAG_XZ_PAYLOAD = 1 << 12
FLAG_MTP_FW = 1 << 13
FLAG_MTP_XZ = 1 << 14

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


def pack_boot_image(
    m1n1: bytes,
    uefi_fd: bytes,
    soc: str,
    flags: int = DEFAULT_FLAGS,
    *,
    win_flags: int = 0,
    mtp_fw: bytes | None = None,
) -> tuple[bytes, AsiBootManifest]:
    """Bundle m1n1.bin + UEFI .fd + optional MTP FW + SoC metadata into an ASIBOOT0 image."""
    if not m1n1:
        raise BootImageError("m1n1 image is empty")
    if not uefi_fd:
        raise BootImageError("UEFI FD image is empty")
    if not (0 <= flags <= 0xFFFFFFFF):
        raise BootImageError(f"flags out of 32-bit unsigned range: {flags:#x}")
    if not (0 <= win_flags <= 0xFFFFFFFFFFFFFFFF):
        raise BootImageError(f"win_flags out of 64-bit unsigned range: {win_flags:#x}")

    if mtp_fw is not None:
        if not mtp_fw:
            raise BootImageError("MTP firmware image is empty")
        effective_flags = flags | FLAG_MTP_FW | FLAG_MTP_XZ
    else:
        if flags & (FLAG_MTP_FW | FLAG_MTP_XZ):
            raise BootImageError("FLAG_MTP_FW/FLAG_MTP_XZ requires an MTP firmware payload")
        effective_flags = flags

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
        explicit_win_flags=win_flags,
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
        explicit_win_flags=win_flags,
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

    header_block = header + mtp_ext_bytes
    image = b"".join(
        (
            m1n1,
            b"\0" * (manifest_offset - len(m1n1)),
            header_block,
            b"\0" * (payload_offset - len(header_block)),
            compressed,
            mtp_pad_bytes,
            mtp_compressed,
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
        explicit_win_flags=win_flags,
        mtp_fw_offset=mtp_fw_offset,
        mtp_fw_size=mtp_fw_size,
        mtp_fw_compressed_size=mtp_fw_compressed_size,
        mtp_fw_crc32=mtp_fw_crc32,
        mtp_fw_ext_crc32=mtp_fw_ext_crc32,
        mtp_fw_sha256=mtp_fw_sha256,
    )
    return image, manifest


def _find_manifest_offsets(image: bytes) -> list[int]:
    return [
        off
        for off in range(0, len(image) - len(IMAGE_MAGIC) + 1, IMAGE_ALIGNMENT)
        if image.startswith(IMAGE_MAGIC, off)
    ]


def verify_and_unpack_all(image: bytes) -> tuple[AsiBootManifest, bytes, bytes, bytes | None]:
    """Fully verify an ASIBOOT0 image (structure, CRC32s, SHA256s, optional MTP FW) and unpack it."""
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

    mtp_fw_offset = 0
    mtp_fw_size = 0
    mtp_fw_compressed_size = 0
    mtp_fw_crc32 = 0
    mtp_fw_ext_crc32 = 0
    mtp_fw_sha256 = b""
    mtp_fw_data: bytes | None = None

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
        raw_ext = bytearray(image[header_end : header_end + MTP_EXT_SIZE])
        raw_ext[_MTP_EXT_CRC32_OFFSET : _MTP_EXT_CRC32_OFFSET + 4] = b"\0\0\0\0"
        actual_ext_crc = binascii.crc32(raw_ext) & 0xFFFFFFFF
        if actual_ext_crc != mtp_fw_ext_crc32:
            raise BootImageError(
                f"MTPFW extension CRC32 mismatch: got {actual_ext_crc:#010x}, "
                f"expected {mtp_fw_ext_crc32:#010x}"
            )
        header_end += MTP_EXT_SIZE

    if payload_start > len(image) or payload_end > len(image) or (
        not has_mtp_fw and payload_end != len(image)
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
        if mtp_start < payload_end or mtp_start > len(image) or mtp_end != len(image):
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
    )
    return manifest, m1n1, uefi_fd, mtp_fw_data


def verify_and_unpack(image: bytes) -> tuple[AsiBootManifest, bytes, bytes]:
    """Fully verify an ASIBOOT0 image (structure, CRC32s, SHA256s) and unpack (manifest, m1n1, uefi)."""
    manifest, m1n1, uefi_fd, _ = verify_and_unpack_all(image)
    return manifest, m1n1, uefi_fd


def _print_manifest(path: Path, total_size: int, m: AsiBootManifest) -> None:
    ratio = (100.0 * m.compressed_size / m.uncompressed_size) if m.uncompressed_size else 0.0
    print(f"ASIBOOT0 VERIFIED: {path}")
    print(f"  Total image size : {total_size:,} bytes ({total_size / (1024 * 1024):.2f} MiB)")
    print(f"  SoC / Chip ID    : {m.soc_name} (0x{m.chip_id:04x})")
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


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Pack or verify a standalone ASIBOOT0 (m1n1 + UEFI FD + optional MTP FW) boot image."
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
        "--verify",
        nargs="?",
        const="__SELF__",
        default=None,
        help="Verify packed image (with --output) or verify an existing boot.bin path",
    )
    parser.add_argument("--extract-m1n1", type=Path, help="Optional output path to unpack m1n1.bin")
    parser.add_argument("--extract-uefi", type=Path, help="Optional output path to unpack UEFI .fd")
    parser.add_argument(
        "--extract-mtp-fw",
        type=Path,
        help="Optional output path to unpack embedded MTP trackpad firmware",
    )
    args = parser.parse_args(argv)

    try:
        # Standalone verify mode: --verify <path> without packing inputs
        if args.verify and args.verify != "__SELF__" and not args.output:
            img_path = Path(args.verify)
            _assert_safe_regular_path(img_path, "verify input")
            raw = img_path.read_bytes()
            manifest, m1n1, uefi_fd, mtp_fw = verify_and_unpack_all(raw)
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
            return 0

        # Pack mode
        if not (args.m1n1 and args.uefi and args.soc and args.output):
            parser.error(
                "packing requires --m1n1, --uefi, --soc, and --output "
                "(or use --verify <boot.bin> to inspect an existing image)"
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

        image, manifest = pack_boot_image(
            m1n1_bytes,
            uefi_bytes,
            args.soc,
            flags=args.flags,
            win_flags=args.win_flags,
            mtp_fw=mtp_fw_bytes,
        )
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(image)

        # Always run post-write integrity verification when --verify is requested (or readback check)
        if args.verify is not None:
            verify_path = args.output if args.verify == "__SELF__" else Path(args.verify)
            _assert_safe_regular_path(verify_path, "verify")
            readback = verify_path.read_bytes()
            v_manifest, v_m1n1, v_uefi, v_mtp_fw = verify_and_unpack_all(readback)
            if v_m1n1 != m1n1_bytes or v_uefi != uefi_bytes or v_mtp_fw != mtp_fw_bytes:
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

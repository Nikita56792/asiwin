#!/usr/bin/env python3
"""Pytest & standalone red-team verification suite for hypervisor/pack_boot_bin.py."""

from __future__ import annotations

import binascii
import contextlib
import io
from pathlib import Path
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import pack_boot_bin as pbb  # noqa: E402


def expect_error(fn, substr: str) -> None:
    try:
        fn()
    except pbb.BootImageError as exc:
        if substr not in str(exc):
            raise AssertionError(f"Expected {substr!r} in error {str(exc)!r}") from exc
        return
    raise AssertionError(f"Expected BootImageError containing {substr!r}, but succeeded")


def _sample_blobs() -> tuple[bytes, bytes, bytes]:
    m1n1 = b"M1N1_TEST_BLOB_" * 2048 + b"\x01\x02\x03"
    uefi = b"UEFI_FD_PAYLOAD" * 4096
    mtp_fw = b"HIDF" + struct.pack("<IIII", 1, 20, 4096, 16) + (b"TPMT_FW_J413_" * 320)[:4096]
    return m1n1, uefi, mtp_fw


def _make_valid_bgrt_bmp(width: int = 17, height: int = 9) -> bytes:
    """Build a minimal ACPI 6.5 BGRT-compliant 24-bit uncompressed bottom-up BMP."""
    row_bytes = ((width * 3) + 3) & ~3
    pixel_bytes = row_bytes * height
    file_size = pbb.BGRT_BMP_HEADER_SIZE + pixel_bytes
    file_hdr = struct.pack("<2sIHHI", b"BM", file_size, 0, 0, pbb.BGRT_BMP_HEADER_SIZE)
    dib_hdr = struct.pack(
        "<IiiHHIIIIII",
        40,           # biSize (BITMAPINFOHEADER)
        width,        # biWidth
        height,       # biHeight (>0: bottom-up)
        1,            # biPlanes
        24,           # biBitCount (24-bit RGB)
        0,            # biCompression (BI_RGB)
        pixel_bytes,  # biSizeImage
        2835,         # biXPelsPerMeter
        2835,         # biYPelsPerMeter
        0,            # biClrUsed
        0,            # biClrImportant
    )
    pixels = bytes((i * 17 + 3) & 0xFF for i in range(pixel_bytes))
    return file_hdr + dib_hdr + pixels


def _recompute_header_crc(raw_image: bytearray, manifest_offset: int) -> None:
    raw_hdr = bytearray(raw_image[manifest_offset : manifest_offset + pbb.MANIFEST_SIZE])
    raw_hdr[pbb._HEADER_CRC32_OFFSET : pbb._HEADER_CRC32_OFFSET + 4] = b"\0\0\0\0"
    new_crc = binascii.crc32(raw_hdr) & 0xFFFFFFFF
    struct.pack_into("<I", raw_image, manifest_offset + pbb._HEADER_CRC32_OFFSET, new_crc)


def test_v1_round_trip_all_target_socs() -> None:
    """All 4 target SoCs (M2 T8112 + M4 family T8132/T6040/T6041) pack and verify cleanly."""
    m1n1, uefi, _ = _sample_blobs()
    soc_matrix = (
        ("t8112", 0x8112, 36),  # M2 (Mac14,2)
        ("t8132", 0x8132, 42),  # M4 (Mac16,13 J715AP, 16 GB RAM)
        ("t6040", 0x6040, 42),  # M4 Pro
        ("t6041", 0x6041, 42),  # M4 Max (Mac16,5)
    )
    for soc_name, expected_chip_id, expected_pa_bits in soc_matrix:
        assert pbb.SOC_TABLE[soc_name] == (expected_chip_id, soc_name, expected_pa_bits)
        image, manifest = pbb.pack_boot_image(m1n1, uefi, soc_name)
        assert manifest.soc_name == soc_name
        assert manifest.chip_id == expected_chip_id
        assert manifest.format_version == pbb.FORMAT_VERSION
        assert manifest.layout_version == pbb.LAYOUT_VERSION
        assert manifest.header_size == pbb.MANIFEST_SIZE == 160
        assert manifest.manifest_offset % pbb.IMAGE_ALIGNMENT == 0
        assert manifest.payload_offset == pbb.IMAGE_ALIGNMENT
        assert manifest.explicit_win_flags == 0
        assert manifest.mtp_fw_size == 0
        assert manifest.bgrt_size == 0
        assert (manifest.flags & (pbb.FLAG_MTP_FW | pbb.FLAG_MTP_XZ)) == 0
        assert (manifest.flags & (pbb.FLAG_BGRT_BMP | pbb.FLAG_BGRT_XZ)) == 0
        # Verify former reserved_tail[8] at offset 152..160 is strictly zero in v1 mode
        assert image[manifest.manifest_offset + 152 : manifest.manifest_offset + 160] == b"\0" * 8

        v_man, v_m1n1, v_uefi = pbb.verify_and_unpack(image)
        assert v_man == manifest and v_m1n1 == m1n1 and v_uefi == uefi

        v_man2, v_m1n1_2, v_uefi_2, v_mtp_none = pbb.verify_and_unpack_all(image)
        assert v_man2 == manifest and v_m1n1_2 == m1n1 and v_uefi_2 == uefi and v_mtp_none is None

        v_man3, v_m1n1_3, v_uefi_3, v_mtp3, v_bgrt3 = pbb.verify_and_unpack_full(image)
        assert (
            v_man3 == manifest
            and v_m1n1_3 == m1n1
            and v_uefi_3 == uefi
            and v_mtp3 is None
            and v_bgrt3 is None
        )


def test_invalid_chip_id_and_corrupt_crc_rejection() -> None:
    """Reject unknown SoCs, mismatched/invalid chip IDs, and corrupted header/m1n1/UEFI CRCs."""
    m1n1, uefi, _ = _sample_blobs()

    # Unknown SoCs rejected at pack time
    for bad_soc in ("t9999", "m4ultra", ""):
        expect_error(lambda s=bad_soc: pbb.pack_boot_image(m1n1, uefi, s), "unsupported SoC")

    image, manifest = pbb.pack_boot_image(m1n1, uefi, "t8132")
    moff = manifest.manifest_offset

    # Invalid chip_id (0x9999) even WITH recomputed header_crc32 -> rejected
    bad_chip = bytearray(image)
    struct.pack_into("<I", bad_chip, moff + 16, 0x9999)
    _recompute_header_crc(bad_chip, moff)
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_chip)), "SoC metadata mismatch")

    # Cross-SoC chip_id mismatch (soc_name='t8132' with t6041 chip_id 0x6041) -> rejected
    swapped_chip = bytearray(image)
    struct.pack_into("<I", swapped_chip, moff + 16, 0x6041)
    _recompute_header_crc(swapped_chip, moff)
    expect_error(lambda: pbb.verify_and_unpack(bytes(swapped_chip)), "SoC metadata mismatch")

    # Tampered trailing NUL byte inside soc_name[16] MUST be rejected
    tampered_soc = bytearray(image)
    tampered_soc[moff + 20 + 15] = 0xFF
    expect_error(lambda: pbb.verify_and_unpack(bytes(tampered_soc)), "soc_name")

    # Corrupt header_crc32 field directly -> header CRC32 mismatch
    bad_hdr_crc = bytearray(image)
    bad_hdr_crc[moff + pbb._HEADER_CRC32_OFFSET] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_hdr_crc)), "header CRC32")

    # Single bit-flip in m1n1 payload -> m1n1 CRC32 mismatch
    bad_m1n1 = bytearray(image)
    bad_m1n1[16] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_m1n1)), "m1n1 CRC32")

    # Corrupt payload_crc32 with recomputed valid header_crc32 -> UEFI FD CRC32 mismatch
    bad_pay_crc = bytearray(image)
    bad_pay_crc[moff + 76] ^= 0x80
    _recompute_header_crc(bad_pay_crc, moff)
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_pay_crc)), "UEFI FD CRC32")


def test_padding_bounds_flags_and_device_guards() -> None:
    """Reject non-zero padding, out-of-range flags, /dev paths, and truncated payloads."""
    m1n1, uefi, _ = _sample_blobs()
    image, manifest = pbb.pack_boot_image(m1n1, uefi, "t8112")

    # Non-zero padding between m1n1 and manifest -> rejected
    bad_pad = bytearray(image)
    bad_pad[len(m1n1)] = 0xAA
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_pad)), "non-zero padding")

    # Non-zero padding between manifest header and XZ payload -> rejected
    bad_hpad = bytearray(image)
    bad_hpad[manifest.manifest_offset + pbb.MANIFEST_SIZE] = 0x55
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_hpad)), "non-zero padding")

    # Out-of-range flags and win_flags rejected cleanly as BootImageError
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", flags=-1), "flags")
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", flags=1 << 32), "flags")
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", win_flags=-1), "win_flags")
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", win_flags=1 << 64), "win_flags")

    # Refusal of /dev/* paths
    expect_error(
        lambda: pbb._assert_safe_regular_path(Path("/dev/null"), "output"), "refusing device"
    )

    # Truncated XZ stream rejected cleanly
    expect_error(lambda: pbb.verify_and_unpack(image[:-4]), "payload bounds")


def test_explicit_win_flags_64bit_and_crc_protection() -> None:
    """Full 64-bit explicit_win_flags round-trips at offset 152 and is header-CRC32 protected."""
    m1n1, uefi, _ = _sample_blobs()
    full_win_flags = 0x00000001_003F0FFF
    img_wf, man_wf = pbb.pack_boot_image(m1n1, uefi, "t6041", win_flags=full_win_flags)
    assert man_wf.explicit_win_flags == full_win_flags
    raw_wf = struct.unpack_from("<Q", img_wf, man_wf.manifest_offset + 152)[0]
    assert raw_wf == full_win_flags

    v_man_wf, v_m1n1_wf, v_uefi_wf = pbb.verify_and_unpack(img_wf)
    assert v_man_wf == man_wf and v_man_wf.explicit_win_flags == full_win_flags
    assert v_m1n1_wf == m1n1 and v_uefi_wf == uefi

    # Flipping a bit in explicit_win_flags MUST fail manifest header CRC32
    bad_wf = bytearray(img_wf)
    bad_wf[man_wf.manifest_offset + 154] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_wf)), "header CRC32")


def test_mtp_fw_round_trip_and_fault_injection() -> None:
    """Optional embedded MTP trackpad firmware round-trip, CRC32, SHA256, and fault injection."""
    m1n1, uefi, mtp_fw = _sample_blobs()
    img_mtp, man_mtp = pbb.pack_boot_image(
        m1n1, uefi, "t8112", win_flags=0x003F07FF, mtp_fw=mtp_fw
    )
    assert (man_mtp.flags & (pbb.FLAG_MTP_FW | pbb.FLAG_MTP_XZ)) == (
        pbb.FLAG_MTP_FW | pbb.FLAG_MTP_XZ
    )
    assert man_mtp.mtp_fw_offset % pbb.IMAGE_ALIGNMENT == 0
    assert man_mtp.mtp_fw_offset >= man_mtp.payload_offset + man_mtp.compressed_size
    assert man_mtp.mtp_fw_size == len(mtp_fw)
    assert man_mtp.mtp_fw_crc32 == (binascii.crc32(mtp_fw) & 0xFFFFFFFF)

    # 3-tuple backward-compatible API still verifies MTP FW internally
    v_m3, v_m1, v_u1 = pbb.verify_and_unpack(img_mtp)
    assert v_m3 == man_mtp and v_m1 == m1n1 and v_u1 == uefi
    # 4-tuple API unpacks exact MTP FW bytes
    v_m4, v_m1_4, v_u1_4, v_mtp_4 = pbb.verify_and_unpack_all(img_mtp)
    assert v_m4 == man_mtp and v_m1_4 == m1n1 and v_u1_4 == uefi and v_mtp_4 == mtp_fw

    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", mtp_fw=b""), "MTP firmware")
    expect_error(
        lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", flags=pbb.DEFAULT_FLAGS | pbb.FLAG_MTP_FW),
        "FLAG_MTP_FW",
    )

    # Corrupt MTPFW000 extension magic
    bad_ext_magic = bytearray(img_mtp)
    bad_ext_magic[man_mtp.manifest_offset + pbb.MANIFEST_SIZE] ^= 0xFF
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_ext_magic)), "MTPFW extension magic")

    # Corrupt MTPFW000 extension body (CRC32 mismatch)
    bad_ext_crc = bytearray(img_mtp)
    bad_ext_crc[man_mtp.manifest_offset + pbb.MANIFEST_SIZE + 32] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_ext_crc)), "MTPFW extension CRC32")

    # Non-zero padding after MTPFW000 extension before UEFI payload
    bad_ext_pad = bytearray(img_mtp)
    bad_ext_pad[man_mtp.manifest_offset + pbb.MANIFEST_SIZE + pbb.MTP_EXT_SIZE] = 0x42
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_ext_pad)), "non-zero padding")

    # Non-zero padding between UEFI payload and MTP FW
    uefi_end = man_mtp.manifest_offset + man_mtp.payload_offset + man_mtp.compressed_size
    bad_inter_pad = bytearray(img_mtp)
    bad_inter_pad[uefi_end] = 0x77
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_inter_pad)), "non-zero padding")

    # Bit-flip inside MTP FW XZ stream -> rejected
    bad_mtp_data = bytearray(img_mtp)
    bad_mtp_data[-8] ^= 0x80
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_mtp_data)), "MTP firmware")

    # Truncated MTP FW -> rejected
    expect_error(lambda: pbb.verify_and_unpack(img_mtp[:-4]), "MTP firmware bounds")

    # Synthetic raw (non-XZ) MTP FW: valid unpacks cleanly, 1-bit flip -> MTP firmware CRC32
    raw_flags = man_mtp.flags & ~pbb.FLAG_MTP_XZ
    raw_hdr_zero = pbb._pack_header_bytes(
        flags=raw_flags,
        chip_id=man_mtp.chip_id,
        soc_name=man_mtp.soc_name,
        m1n1_size=man_mtp.m1n1_size,
        payload_offset=man_mtp.payload_offset,
        compressed_size=man_mtp.compressed_size,
        uncompressed_size=man_mtp.uncompressed_size,
        m1n1_crc32=man_mtp.m1n1_crc32,
        payload_crc32=man_mtp.payload_crc32,
        header_crc32=0,
        m1n1_sha256=man_mtp.m1n1_sha256,
        payload_sha256=man_mtp.payload_sha256,
        explicit_win_flags=man_mtp.explicit_win_flags,
    )
    raw_hdr_crc = binascii.crc32(raw_hdr_zero) & 0xFFFFFFFF
    raw_hdr = pbb._pack_header_bytes(
        flags=raw_flags,
        chip_id=man_mtp.chip_id,
        soc_name=man_mtp.soc_name,
        m1n1_size=man_mtp.m1n1_size,
        payload_offset=man_mtp.payload_offset,
        compressed_size=man_mtp.compressed_size,
        uncompressed_size=man_mtp.uncompressed_size,
        m1n1_crc32=man_mtp.m1n1_crc32,
        payload_crc32=man_mtp.payload_crc32,
        header_crc32=raw_hdr_crc,
        m1n1_sha256=man_mtp.m1n1_sha256,
        payload_sha256=man_mtp.payload_sha256,
        explicit_win_flags=man_mtp.explicit_win_flags,
    )
    raw_ext_zero = pbb._pack_mtp_ext_bytes(
        mtp_fw_offset=man_mtp.mtp_fw_offset,
        mtp_fw_size=len(mtp_fw),
        mtp_fw_compressed_size=len(mtp_fw),
        mtp_fw_crc32=man_mtp.mtp_fw_crc32,
        ext_crc32=0,
        mtp_fw_sha256=man_mtp.mtp_fw_sha256,
    )
    raw_ext_crc = binascii.crc32(raw_ext_zero) & 0xFFFFFFFF
    raw_ext = pbb._pack_mtp_ext_bytes(
        mtp_fw_offset=man_mtp.mtp_fw_offset,
        mtp_fw_size=len(mtp_fw),
        mtp_fw_compressed_size=len(mtp_fw),
        mtp_fw_crc32=man_mtp.mtp_fw_crc32,
        ext_crc32=raw_ext_crc,
        mtp_fw_sha256=man_mtp.mtp_fw_sha256,
    )
    mtp_start = man_mtp.manifest_offset + man_mtp.mtp_fw_offset
    raw_img = bytearray(img_mtp[:mtp_start] + mtp_fw)
    raw_img[man_mtp.manifest_offset : man_mtp.manifest_offset + pbb.MANIFEST_SIZE] = raw_hdr
    raw_img[
        man_mtp.manifest_offset + pbb.MANIFEST_SIZE : man_mtp.manifest_offset
        + pbb.MANIFEST_SIZE
        + pbb.MTP_EXT_SIZE
    ] = raw_ext
    _, _, _, v_raw_mtp = pbb.verify_and_unpack_all(bytes(raw_img))
    assert v_raw_mtp == mtp_fw
    raw_img[mtp_start + 32] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(raw_img)), "MTP firmware CRC32")


def test_bgrt_bmp_validation_and_packing() -> None:
    """Validate ACPI 6.5 BGRT 24-bit bottom-up BMP contract, packing, and fault injection."""
    m1n1, uefi, mtp_fw = _sample_blobs()
    bmp = _make_valid_bgrt_bmp(width=17, height=9)

    info = pbb.validate_bgrt_bmp(bmp)
    assert info.width == 17
    assert info.height == 9
    assert info.row_bytes == 52  # ((17 * 3) + 3) & ~3
    assert info.pixel_bytes == 52 * 9
    assert info.file_size == len(bmp)

    # Negative BMP format checks matching AsiWinAcpiDxe::TryInstallOptionalBgrt()
    expect_error(lambda: pbb.validate_bgrt_bmp(b""), "empty")
    expect_error(lambda: pbb.validate_bgrt_bmp(b"BM" + b"\0" * 20), "too small")

    bad_sig = bytearray(bmp)
    bad_sig[0:2] = b"PN"
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_sig)), "signature")

    bad_size = bytearray(bmp)
    struct.pack_into("<I", bad_size, 2, len(bmp) + 4)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_size)), "declared file size")

    bad_off = bytearray(bmp)
    struct.pack_into("<I", bad_off, 10, 122)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_off)), "pixel offset")

    bad_dib = bytearray(bmp)
    struct.pack_into("<I", bad_dib, 14, 108)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_dib)), "DIB header size")

    bad_planes = bytearray(bmp)
    struct.pack_into("<H", bad_planes, 26, 2)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_planes)), "planes")

    bad_bpp = bytearray(bmp)
    struct.pack_into("<H", bad_bpp, 28, 32)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_bpp)), "bit depth")

    bad_comp = bytearray(bmp)
    struct.pack_into("<I", bad_comp, 30, 1)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_comp)), "compression")

    bad_topdown = bytearray(bmp)
    struct.pack_into("<i", bad_topdown, 22, -9)
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(bad_topdown)), "bottom-up")

    trunc_pixels = bytearray(bmp[:-8])
    struct.pack_into("<I", trunc_pixels, 2, len(trunc_pixels))
    expect_error(lambda: pbb.validate_bgrt_bmp(bytes(trunc_pixels)), "truncated pixel")

    # Pack BGRT BMP standalone (no MTP) on t8132 (Mac16,13 J715AP)
    img_bgrt, man_bgrt = pbb.pack_boot_image(m1n1, uefi, "t8132", bgrt_bmp=bmp)
    assert (man_bgrt.flags & (pbb.FLAG_BGRT_BMP | pbb.FLAG_BGRT_XZ)) == (
        pbb.FLAG_BGRT_BMP | pbb.FLAG_BGRT_XZ
    )
    assert (man_bgrt.flags >> 16) == 0  # Must NEVER pollute legacy upper-16 explicit win_flags
    assert man_bgrt.bgrt_offset % pbb.IMAGE_ALIGNMENT == 0
    assert man_bgrt.bgrt_size == len(bmp)
    assert man_bgrt.bgrt_width == 17 and man_bgrt.bgrt_height == 9
    assert img_bgrt[man_bgrt.manifest_offset + pbb.MANIFEST_SIZE :][:8] == pbb.BGRT_EXT_MAGIC

    v_m, v_m1, v_u, v_mtp, v_bmp = pbb.verify_and_unpack_full(img_bgrt)
    assert v_m == man_bgrt and v_m1 == m1n1 and v_u == uefi and v_mtp is None and v_bmp == bmp

    # Pack BOTH MTP FW + BGRT BMP together on t6041 (Mac16,5): MTPFW000 stays at +160, BGRTBMP0 at +232
    img_both, man_both = pbb.pack_boot_image(
        m1n1, uefi, "t6041", win_flags=0x001F07FF, mtp_fw=mtp_fw, bgrt_bmp=bmp
    )
    moff = man_both.manifest_offset
    assert img_both[moff + 160 : moff + 168] == pbb.MTP_EXT_MAGIC
    assert img_both[moff + 232 : moff + 240] == pbb.BGRT_EXT_MAGIC
    assert man_both.payload_offset == pbb.IMAGE_ALIGNMENT
    assert man_both.bgrt_offset >= man_both.mtp_fw_offset + man_both.mtp_fw_compressed_size

    vb_m, vb_m1, vb_u, vb_mtp, vb_bmp = pbb.verify_and_unpack_full(img_both)
    assert (
        vb_m == man_both
        and vb_m1 == m1n1
        and vb_u == uefi
        and vb_mtp == mtp_fw
        and vb_bmp == bmp
    )
    # Existing 4-tuple API remains compatible
    vb_m4, vb_m1_4, vb_u4, vb_mtp4 = pbb.verify_and_unpack_all(img_both)
    assert vb_m4 == man_both and vb_m1_4 == m1n1 and vb_u4 == uefi and vb_mtp4 == mtp_fw

    # BGRT fault-injection checks
    expect_error(
        lambda: pbb.pack_boot_image(
            m1n1, uefi, "t8132", flags=pbb.DEFAULT_FLAGS | pbb.FLAG_BGRT_BMP
        ),
        "FLAG_BGRT_BMP",
    )

    bad_bmagic = bytearray(img_bgrt)
    bad_bmagic[man_bgrt.manifest_offset + pbb.MANIFEST_SIZE] ^= 0xFF
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_bmagic)), "BGRTBMP extension magic")

    bad_bcrc = bytearray(img_bgrt)
    bad_bcrc[man_bgrt.manifest_offset + pbb.MANIFEST_SIZE + 32] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_bcrc)), "BGRTBMP extension CRC32")

    uefi_end = man_bgrt.manifest_offset + man_bgrt.payload_offset + man_bgrt.compressed_size
    bad_bpad = bytearray(img_bgrt)
    bad_bpad[uefi_end] = 0x33
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_bpad)), "non-zero padding")

    bad_bdata = bytearray(img_bgrt)
    bad_bdata[-6] ^= 0x40
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_bdata)), "BGRT BMP")

    expect_error(lambda: pbb.verify_and_unpack(img_bgrt[:-4]), "BGRT BMP bounds")


def test_cli_pack_inspect_verify_and_extract_m4_socs() -> None:
    """CLI --soc t8132/t6040/t6041, --bgrt-bmp, --mtp-fw, --inspect, --verify, and extraction."""
    m1n1, uefi, mtp_fw = _sample_blobs()
    bmp = _make_valid_bgrt_bmp(width=24, height=16)

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        p_m1n1 = tmp / "m1n1.bin"
        p_uefi = tmp / "uefi.fd"
        p_mtp = tmp / "tpmtfw-j715.bin"
        p_bmp = tmp / "bgrt-logo.bmp"
        p_m1n1.write_bytes(m1n1)
        p_uefi.write_bytes(uefi)
        p_mtp.write_bytes(mtp_fw)
        p_bmp.write_bytes(bmp)

        for soc, chip_hex in (("t8132", "0x8132"), ("t6040", "0x6040"), ("t6041", "0x6041")):
            p_out = tmp / f"asiwin-{soc}-boot.bin"
            p_ext_m1n1 = tmp / f"{soc}-m1n1.bin"
            p_ext_uefi = tmp / f"{soc}-uefi.fd"
            p_ext_mtp = tmp / f"{soc}-mtp.bin"
            p_ext_bmp = tmp / f"{soc}-bgrt.bmp"

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = pbb.main(
                    [
                        "--m1n1",
                        str(p_m1n1),
                        "--uefi",
                        str(p_uefi),
                        "--mtp-fw",
                        str(p_mtp),
                        "--bgrt-bmp",
                        str(p_bmp),
                        "--soc",
                        soc,
                        "--win-flags",
                        "0x001F07FF",
                        "--output",
                        str(p_out),
                        "--verify",
                    ]
                )
            assert rc == 0
            out_txt = buf.getvalue()
            assert f"{soc} ({chip_hex}, 42-bit PA)" in out_txt
            assert "24x16 24-bit BMP" in out_txt

            # Standalone --inspect + extract all payloads
            ibuf = io.StringIO()
            with contextlib.redirect_stdout(ibuf):
                rc_ins = pbb.main(
                    [
                        "--inspect",
                        str(p_out),
                        "--extract-m1n1",
                        str(p_ext_m1n1),
                        "--extract-uefi",
                        str(p_ext_uefi),
                        "--extract-mtp-fw",
                        str(p_ext_mtp),
                        "--extract-bgrt-bmp",
                        str(p_ext_bmp),
                    ]
                )
            assert rc_ins == 0
            assert f"{soc} ({chip_hex}, 42-bit PA)" in ibuf.getvalue()
            assert p_ext_m1n1.read_bytes() == m1n1
            assert p_ext_uefi.read_bytes() == uefi
            assert p_ext_mtp.read_bytes() == mtp_fw
            assert p_ext_bmp.read_bytes() == bmp

        # Corrupt image MUST fail --inspect with exit code 1
        corrupt = bytearray((tmp / "asiwin-t8132-boot.bin").read_bytes())
        corrupt[32] ^= 0xFF
        p_corrupt = tmp / "corrupt.bin"
        p_corrupt.write_bytes(bytes(corrupt))
        ebuf = io.StringIO()
        with contextlib.redirect_stderr(ebuf):
            rc_bad = pbb.main(["--inspect", str(p_corrupt)])
        assert rc_bad == 1
        assert "CRC32" in ebuf.getvalue()

        # Conflicting --verify and --inspect paths MUST fail cleanly
        ebuf2 = io.StringIO()
        with contextlib.redirect_stderr(ebuf2):
            rc_conf = pbb.main(
                [
                    "--verify",
                    str(tmp / "asiwin-t8132-boot.bin"),
                    "--inspect",
                    str(tmp / "asiwin-t6041-boot.bin"),
                ]
            )
        assert rc_conf == 1
        assert "conflicting" in ebuf2.getvalue()


def main() -> None:
    tests = (
        test_v1_round_trip_all_target_socs,
        test_invalid_chip_id_and_corrupt_crc_rejection,
        test_padding_bounds_flags_and_device_guards,
        test_explicit_win_flags_64bit_and_crc_protection,
        test_mtp_fw_round_trip_and_fault_injection,
        test_bgrt_bmp_validation_and_packing,
        test_cli_pack_inspect_verify_and_extract_m4_socs,
    )
    for fn in tests:
        fn()
    print(
        f"[PASS] test_pack_boot_bin ({len(tests)}/{len(tests)} suites: "
        "T8112/T8132/T6040/T6041, --inspect, CRC32, win-flags, MTP FW & BGRT BMP passed)"
    )


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Red-team negative & fault-injection tests for hypervisor/pack_boot_bin.py."""

from __future__ import annotations

import binascii
import os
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


def main() -> None:
    m1n1 = b"M1N1_TEST_BLOB_" * 2048 + b"\x01\x02\x03"
    uefi = b"UEFI_FD_PAYLOAD" * 4096
    mtp_fw = b"HIDF" + struct.pack("<IIII", 1, 20, 4096, 16) + (b"TPMT_FW_J413_" * 320)[:4096]

    # 1. Valid v1 backward-compatible round-trip across supported SoCs (M2 + M4 family)
    for soc_name, expected_chip_id in (
        ("t8112", 0x8112),
        ("t8132", 0x8132),
        ("t6040", 0x6040),
        ("t6041", 0x6041),
    ):
        soc_img, soc_man = pbb.pack_boot_image(m1n1, uefi, soc_name)
        assert soc_man.soc_name == soc_name
        assert soc_man.chip_id == expected_chip_id
        v_s_man, v_s_m1n1, v_s_uefi = pbb.verify_and_unpack(soc_img)
        assert v_s_man == soc_man and v_s_m1n1 == m1n1 and v_s_uefi == uefi

    image, manifest = pbb.pack_boot_image(m1n1, uefi, "t8112")
    assert manifest.manifest_offset % pbb.IMAGE_ALIGNMENT == 0
    assert manifest.payload_offset == pbb.IMAGE_ALIGNMENT
    assert manifest.explicit_win_flags == 0
    assert manifest.mtp_fw_size == 0
    assert (manifest.flags & (pbb.FLAG_MTP_FW | pbb.FLAG_MTP_XZ)) == 0
    # Verify former reserved_tail[8] at offset 152..160 is strictly zero in v1 mode
    assert image[manifest.manifest_offset + 152 : manifest.manifest_offset + 160] == b"\0" * 8
    v_man, v_m1n1, v_uefi = pbb.verify_and_unpack(image)
    assert v_man == manifest
    assert v_m1n1 == m1n1
    assert v_uefi == uefi
    v_man2, v_m1n1_2, v_uefi_2, v_mtp_none = pbb.verify_and_unpack_all(image)
    assert v_man2 == manifest and v_m1n1_2 == m1n1 and v_uefi_2 == uefi and v_mtp_none is None

    # 2. Tampering trailing NUL byte inside soc_name[16] MUST be rejected (previous bypass!)
    tampered = bytearray(image)
    tampered[manifest.manifest_offset + 20 + 15] = 0xFF
    expect_error(lambda: pbb.verify_and_unpack(bytes(tampered)), "soc_name")

    # 3. Single bit-flip in m1n1 payload -> CRC32 mismatch
    bad_m1n1 = bytearray(image)
    bad_m1n1[16] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_m1n1)), "m1n1 CRC32")

    # 4. Non-zero padding between m1n1 and manifest -> rejected
    bad_pad = bytearray(image)
    bad_pad[len(m1n1)] = 0xAA
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_pad)), "non-zero padding")

    # 5. Non-zero padding between manifest header and XZ payload -> rejected
    bad_hpad = bytearray(image)
    bad_hpad[manifest.manifest_offset + pbb.MANIFEST_SIZE] = 0x55
    expect_error(lambda: pbb.verify_and_unpack(bytes(bad_hpad)), "non-zero padding")

    # 6. Out-of-range flags and win_flags rejected cleanly as BootImageError
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", flags=-1), "flags")
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", flags=1 << 32), "flags")
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", win_flags=-1), "win_flags")
    expect_error(lambda: pbb.pack_boot_image(m1n1, uefi, "t8112", win_flags=1 << 64), "win_flags")

    # 7. Refusal of /dev/* paths
    expect_error(
        lambda: pbb._assert_safe_regular_path(Path("/dev/null"), "output"), "refusing device"
    )

    # 8. Truncated XZ stream rejected cleanly
    trunc = image[:-4]
    expect_error(lambda: pbb.verify_and_unpack(trunc), "payload bounds")

    # 9. Full 64-bit explicit_win_flags (AWFL [20:16] = 0x001F0000 + TSO 0x40 + XHC0 bit 21 + hi32)
    full_win_flags = 0x00000001_003F0FFF
    img_wf, man_wf = pbb.pack_boot_image(m1n1, uefi, "t8112", win_flags=full_win_flags)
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

    # 10. Optional embedded MTP trackpad firmware round-trip + CRC32 + SHA256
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

    # 11. MTP FW negative & fault-injection checks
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
    # Raw (uncompressed) MTP FW with corrupted CRC32 -> caught explicitly by MTP firmware CRC32
    raw_mtp_img = bytearray(img_mtp)
    # Flip MTP FW CRC32 check using a synthetic raw (non-XZ) MTP FW image:
    # Build a valid raw-MTP image by clearing FLAG_MTP_XZ and placing raw bytes, then flip a byte.
    raw_flags = (man_mtp.flags & ~pbb.FLAG_MTP_XZ)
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
        man_mtp.manifest_offset + pbb.MANIFEST_SIZE : man_mtp.manifest_offset + pbb.MANIFEST_SIZE + pbb.MTP_EXT_SIZE
    ] = raw_ext
    # Verify valid raw MTP FW unpacks cleanly, then flip 1 bit -> CRC32 mismatch
    _, _, _, v_raw_mtp = pbb.verify_and_unpack_all(bytes(raw_img))
    assert v_raw_mtp == mtp_fw
    raw_img[mtp_start + 32] ^= 0x01
    expect_error(lambda: pbb.verify_and_unpack(bytes(raw_img)), "MTP firmware CRC32")

    # 12. CLI round-trip with --win-flags, --mtp-fw, --verify, and --extract-mtp-fw
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        p_m1n1 = tmp / "m1n1.bin"
        p_uefi = tmp / "uefi.fd"
        p_mtp = tmp / "tpmtfw-j413.bin"
        p_out = tmp / "boot.bin"
        p_ext = tmp / "extracted_mtp.bin"
        p_m1n1.write_bytes(m1n1)
        p_uefi.write_bytes(uefi)
        p_mtp.write_bytes(mtp_fw)

        rc = pbb.main(
            [
                "--m1n1",
                str(p_m1n1),
                "--uefi",
                str(p_uefi),
                "--mtp-fw",
                str(p_mtp),
                "--soc",
                "t8112",
                "--win-flags",
                "0x001F07FF",
                "--output",
                str(p_out),
                "--verify",
            ]
        )
        assert rc == 0

        rc2 = pbb.main(["--verify", str(p_out), "--extract-mtp-fw", str(p_ext)])
        assert rc2 == 0
        assert p_ext.read_bytes() == mtp_fw

    print("[PASS] test_pack_boot_bin (12/12 security, v1 compat, win-flags & MTP FW checks passed)")


if __name__ == "__main__":
    main()

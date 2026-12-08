# SPDX-License-Identifier: MIT
# Copyright (c) 2026 AsiWin Project Contributors
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""Unit and live-kmutil integration tests for tools/boot_entry/m4_macho_boot.py."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import m4_macho_boot as mod


def _make_sample_raw(size: int = 0x5234, entry_offset: int = 0x800) -> bytes:
    """Build a deterministic synthetic ARM64 raw payload (NOPs + sentinel at entry)."""
    nop = struct.pack("<I", 0xD503201F)
    buf = bytearray((nop * ((size + 3) // 4))[:size])
    # Place recognizable ARM64 instructions at offset 0 and entry_offset
    buf[0:8] = struct.pack("<II", 0xD2800609, 0x14000200)
    if entry_offset + 8 <= size:
        buf[entry_offset : entry_offset + 8] = struct.pack("<II", 0xAA0003F3, 0xD65F03C0)
    return bytes(buf)


# ---------------------------------------------------------------------------
# 1. Chip Execute-Window Classification
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("chip_id", "expected"),
    [
        # M1 family -> False
        (0x8103, False),
        (0x6000, False),
        (0x6001, False),
        (0x6002, False),
        # M2 family -> False
        (0x8112, False),
        (0x6020, False),
        (0x6021, False),
        (0x6022, False),
        # M3 family -> False
        (0x8122, False),
        (0x6030, False),
        (0x6031, False),
        (0x6034, False),
        # Exact lower boundaries -> False
        (0x812F, False),
        (0x603F, False),
        # Exact upper outside boundaries -> False
        (0x9000, False),
        (0x7000, False),
        (0x0000, False),
        (-1, False),
        # M4 / A18 Pro / M5 / M6 base & mobile range 0x8130..0x8FFF -> True
        (0x8130, True),
        (0x8132, True),
        (0x8140, True),
        (0x8142, True),
        (0x8152, True),
        (0x8FFF, True),
        # M4 Pro/Max / M5 Pro/Max range 0x6040..0x6FFF -> True
        (0x6040, True),
        (0x6041, True),
        (0x6050, True),
        (0x6FFF, True),
    ],
)
def test_uses_execute_window_table(chip_id: int, expected: bool) -> None:
    assert mod.uses_execute_window(chip_id) is expected


def test_uses_execute_window_rejects_bool_and_non_int() -> None:
    with pytest.raises(TypeError):
        mod.uses_execute_window(True)  # type: ignore[arg-type]
    with pytest.raises(TypeError):
        mod.uses_execute_window("0x8132")  # type: ignore[arg-type]


@pytest.mark.parametrize(
    ("raw_text", "expected"),
    [
        ("0x8132", 0x8132),
        ("8132", 0x8132),
        ("t8132", 0x8132),
        ("T6041", 0x6041),
        ("  t0x8142  ", 0x8142),
    ],
)
def test_parse_chip_id_variants(raw_text: str, expected: int) -> None:
    assert mod.parse_chip_id(raw_text) == expected


@pytest.mark.parametrize("bad_text", ["", "   ", "xyz", "0x10000", "t-1"])
def test_parse_chip_id_invalid(bad_text: str) -> None:
    with pytest.raises(ValueError):
        mod.parse_chip_id(bad_text)


# ---------------------------------------------------------------------------
# 2. wrap_raw_to_macho Structural & Semantic Invariants
# ---------------------------------------------------------------------------


def test_wrap_raw_to_macho_header_segments_and_payload() -> None:
    raw = _make_sample_raw(size=0x12345, entry_offset=0x800)
    macho = mod.wrap_raw_to_macho(raw)

    # Outer header fields
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = (
        struct.unpack_from("<IIIIIIII", macho, 0)
    )
    assert magic == mod.MH_MAGIC_64
    assert cputype == mod.CPU_TYPE_ARM64
    assert cpusubtype == mod.CPU_SUBTYPE_ARM64E_KERNEL
    assert filetype == mod.MH_FILESET
    assert flags == 0
    assert reserved == 0
    assert ncmds >= 10
    assert 32 + sizeofcmds <= mod.TEXT_SEGMENT_SIZE

    # Full layout validation
    report = mod.validate_macho_layout(macho)
    assert report.va_base == mod.DEFAULT_VA_BASE
    assert report.has_text_boot_exec is False
    assert report.has_data_sptm is False
    assert report.text_exec_fileoff == 0x10000
    assert report.text_exec_vmaddr == mod.DEFAULT_VA_BASE + 0x10000
    assert report.text_exec_size == mod.align_up(len(raw), mod.PAGE_SIZE)
    assert report.entry_pc == mod.DEFAULT_VA_BASE + 0x10000 + 0x800
    assert report.x16 == mod.DEFAULT_VA_BASE + 0x10000
    assert report.expected_kcev == 0x10000
    assert report.prelink_kcid_matches is True

    # Segment names and strict absence of __TEXT_BOOT_EXEC
    outer_names = [seg.name for seg in report.outer_segments]
    assert outer_names == [
        "__TEXT",
        "__PRELINK_TEXT",
        "__TEXT_EXEC",
        "__PRELINK_INFO",
        "__DATA",
        "__LINKEDIT",
    ]
    assert "__TEXT_BOOT_EXEC" not in outer_names
    assert "__TEXT_BOOT_EXEC" not in [seg.name for seg in report.kernel_segments]

    # Raw payload preserved byte-for-byte inside __TEXT_EXEC
    assert macho[0x10000 : 0x10000 + len(raw)] == raw
    # Zero padding from end of raw to end of __TEXT_EXEC page
    pad_len = report.text_exec_size - len(raw)
    assert macho[0x10000 + len(raw) : 0x10000 + report.text_exec_size] == b"\x00" * pad_len

    # Deterministic UUID derived from SHA-256 of raw
    expected_uuid16 = hashlib.sha256(raw).digest()[:16]
    prelink_seg = next(s for s in report.outer_segments if s.name == "__PRELINK_INFO")
    plist_raw = macho[prelink_seg.fileoff : prelink_seg.fileoff + prelink_seg.filesize].rstrip(b"\x00")
    plist_obj = plistlib.loads(plist_raw)
    assert plist_obj["_PrelinkInfoDictionary"] == []
    assert plist_obj["_PrelinkKCID"] == expected_uuid16

    # __DATA is zero-filled RW 1 page
    data_seg = next(s for s in report.outer_segments if s.name == "__DATA")
    assert data_seg.filesize == mod.PAGE_SIZE
    assert data_seg.initprot == mod.VM_PROT_RW
    assert macho[data_seg.fileoff : data_seg.fileoff + data_seg.filesize] == b"\x00" * mod.PAGE_SIZE


def test_wrap_raw_to_macho_custom_entry_and_va_base() -> None:
    raw = _make_sample_raw(size=0x4000, entry_offset=0x100)
    custom_va = 0xFFFFFE0010000000
    macho = mod.wrap_raw_to_macho(raw, entry_offset=0x100, va_base=custom_va)
    report = mod.validate_macho_layout(macho)
    assert report.va_base == custom_va
    assert report.entry_pc == custom_va + 0x10000 + 0x100
    assert report.x16 == custom_va + 0x10000
    assert report.expected_kcev == 0x10000


def test_wrap_raw_to_macho_validation_errors() -> None:
    with pytest.raises(ValueError, match="empty"):
        mod.wrap_raw_to_macho(b"")
    with pytest.raises(ValueError, match="out of range"):
        mod.wrap_raw_to_macho(b"\x00" * 0x400, entry_offset=0x800)
    with pytest.raises(ValueError, match="4-byte"):
        mod.wrap_raw_to_macho(b"\x00" * 0x1000, entry_offset=0x802)
    with pytest.raises(ValueError, match="16 KiB"):
        mod.wrap_raw_to_macho(b"\x00" * 0x1000, entry_offset=0x800, va_base=0xFFFFFE0007004001)


# ---------------------------------------------------------------------------
# 3. expand_execute_window & write_sparse_macho
# ---------------------------------------------------------------------------


def test_expand_execute_window_shifts_outer_and_inner_headers() -> None:
    raw = _make_sample_raw(size=0x15000, entry_offset=0x800)
    macho = mod.wrap_raw_to_macho(raw)
    orig_report = mod.validate_macho_layout(macho)

    expanded = mod.expand_execute_window(
        macho,
        slot_bytes=16 << 20,
        window_bytes=128 << 20,
        window_align=2 << 20,
    )
    # Must unpack as 4-tuple[bytes, int, bytes, int]
    head, zero_hole_len, tail, text_exec_size = expanded
    assert isinstance(head, bytes)
    assert isinstance(zero_hole_len, int)
    assert isinstance(tail, bytes)
    assert isinstance(text_exec_size, int)

    expected_te_size = (16 << 20) + ((2 << 20) - 0x4000) + (128 << 20)
    assert text_exec_size == expected_te_size
    assert zero_hole_len == expected_te_size - orig_report.text_exec_size
    assert expanded.growth == zero_hole_len
    assert expanded.total_size == len(head) + zero_hole_len + len(tail)
    assert len(head) == 0x10000 + orig_report.text_exec_size
    assert len(tail) == 3 * mod.PAGE_SIZE  # __PRELINK_INFO + __DATA + __LINKEDIT

    # Verify outer + inner segments in head were shifted consistently
    # (Reconstruct a smaller custom expansion in memory to run full validate_macho_layout!)
    small_expanded = mod.expand_execute_window(
        macho,
        slot_bytes=256 << 10,
        window_bytes=512 << 10,
        window_align=64 << 10,
    )
    materialized = small_expanded.head + (b"\x00" * small_expanded.zero_hole_len) + small_expanded.tail
    rep = mod.validate_macho_layout(materialized)
    assert rep.text_exec_size == (256 << 10) + ((64 << 10) - 0x4000) + (512 << 10)
    assert rep.fixups_dataoff == orig_report.fixups_dataoff + small_expanded.zero_hole_len
    assert rep.prelink_kcid_matches is True
    assert rep.has_text_boot_exec is False

    # Idempotent if already >= target execute window size
    again = mod.expand_execute_window(
        materialized,
        slot_bytes=256 << 10,
        window_bytes=512 << 10,
        window_align=64 << 10,
    )
    assert again.zero_hole_len == 0
    assert again.text_exec_size == rep.text_exec_size
    assert again.head + again.tail == materialized


def test_expand_execute_window_rejects_bad_params_and_boot_exec() -> None:
    macho = mod.wrap_raw_to_macho(_make_sample_raw())
    with pytest.raises(ValueError, match="slot_bytes"):
        mod.expand_execute_window(macho, slot_bytes=0)
    with pytest.raises(ValueError, match="window_bytes"):
        mod.expand_execute_window(macho, window_bytes=-0x4000)
    with pytest.raises(ValueError, match="window_align"):
        mod.expand_execute_window(macho, window_align=0x3000)

    # Inject __TEXT_BOOT_EXEC segment name over __DATA to test rejection
    corrupted = bytearray(macho)
    data_idx = corrupted.find(b"__DATA\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00")
    assert data_idx > 0
    corrupted[data_idx : data_idx + 16] = b"__TEXT_BOOT_EXEC"
    with pytest.raises(ValueError, match="__TEXT_BOOT_EXEC"):
        mod.expand_execute_window(bytes(corrupted))


def test_write_sparse_macho_creates_real_sparse_file_and_validates(tmp_path: Path) -> None:
    raw = _make_sample_raw(size=0x25000, entry_offset=0x800)
    macho = mod.wrap_raw_to_macho(raw)
    head, zero_hole_len, tail, text_exec_size = mod.expand_execute_window(
        macho,
        slot_bytes=16 << 20,
        window_bytes=128 << 20,
        window_align=2 << 20,
    )

    out_file = tmp_path / "stage1-ctxr.macho"
    write_res = mod.write_sparse_macho(out_file, head, zero_hole_len, tail)

    assert write_res.logical_size == len(head) + zero_hole_len + len(tail)
    assert out_file.stat().st_size == write_res.logical_size
    assert write_res.logical_size > 145 << 20

    # On APFS / sparse filesystems, allocated bytes must be far smaller than 146 MiB
    if sys.platform == "darwin":
        assert write_res.allocated_bytes < 8 << 20

    # Validate layout directly on the sparse file (without reading the 140 MiB zero hole)
    report = mod.validate_macho_layout(out_file)
    assert report.logical_size == write_res.logical_size
    assert report.text_exec_size == text_exec_size
    assert report.has_text_boot_exec is False
    assert report.prelink_kcid_matches is True

    # Spot-check payload bytes at 0x10000 and zeros inside the hole
    with out_file.open("rb") as fh:
        fh.seek(0x10000)
        assert fh.read(len(raw)) == raw
        fh.seek(len(head) + (zero_hole_len // 2))
        assert fh.read(4096) == b"\x00" * 4096


# ---------------------------------------------------------------------------
# 4. kmutil Inspect Output Parser & Live macOS kmutil Verification
# ---------------------------------------------------------------------------


def test_parse_kmutil_inspect_output_decimal_and_hex() -> None:
    sample_dec = """
boot kernel collection at /tmp/test.macho (423B95B9-DC4A-81A9-9F1B-D220554B888E):
Mach-O boot properties derived for boot kernel collection:
{
    kclo : 18446741874803752960
    kcep : 18446741874803820544
    kcev : 65536
    kcrf : 0
    kcrz : 153141248
    kcbf : 0
    kcbz : 0
    kcwf : 153141248
    kcwz : 32768
    kclf : 153174016
    kclz : 16384
}
"""
    props = mod.parse_kmutil_inspect_output(sample_dec)
    assert props["kclo"] == 0xFFFFFE0007004000
    assert props["kcep"] == 0xFFFFFE0007014800
    assert props["kcev"] == 0x10000
    assert props["kcbz"] == 0
    assert props["kcrz"] == 153141248

    sample_hex = "{\n  kcbz : 0x0\n  kcrz : 0x920c000\n  kcev : 0x10000\n}\n"
    hex_props = mod.parse_kmutil_inspect_output(sample_hex)
    assert hex_props == {"kcbz": 0, "kcrz": 0x920C000, "kcev": 0x10000}

    with pytest.raises(ValueError, match="No Mach-O boot properties"):
        mod.parse_kmutil_inspect_output("not valid output")


@pytest.mark.skipif(shutil.which("kmutil") is None, reason="kmutil only available on macOS")
def test_live_kmutil_inspect_unpadded_and_sparse_ctxr(tmp_path: Path) -> None:
    raw = _make_sample_raw(size=0x18123, entry_offset=0x800)
    macho = mod.wrap_raw_to_macho(raw)

    unpadded_path = tmp_path / "unpadded.macho"
    mod.write_sparse_macho(unpadded_path, macho, 0, b"")

    res_unpadded = mod.run_kmutil_inspect(unpadded_path)
    assert res_unpadded.returncode == 0, res_unpadded.stderr
    assert res_unpadded.sptm_disabled is True
    assert res_unpadded.properties["kcbz"] == 0
    assert res_unpadded.properties["kcbf"] == 0
    assert res_unpadded.properties["kcsz"] == 0
    assert res_unpadded.properties["kclo"] == mod.DEFAULT_VA_BASE
    assert res_unpadded.properties["kcep"] == mod.DEFAULT_VA_BASE + 0x10000 + 0x800
    assert res_unpadded.properties["kcev"] == 0x10000
    assert res_unpadded.properties["kcrz"] == 0x10000 + mod.align_up(len(raw), mod.PAGE_SIZE)

    expanded = mod.expand_execute_window(macho, slot_bytes=16 << 20, window_bytes=128 << 20)
    ctxr_path = tmp_path / "ctxr.macho"
    mod.write_sparse_macho(ctxr_path, expanded.head, expanded.zero_hole_len, expanded.tail)

    res_ctxr = mod.run_kmutil_inspect(ctxr_path)
    assert res_ctxr.returncode == 0, res_ctxr.stderr
    assert res_ctxr.sptm_disabled is True
    assert res_ctxr.properties["kcbz"] == 0
    assert res_ctxr.properties["kcbf"] == 0
    assert res_ctxr.properties["kclo"] == mod.DEFAULT_VA_BASE
    assert res_ctxr.properties["kcep"] == mod.DEFAULT_VA_BASE + 0x10000 + 0x800
    assert res_ctxr.properties["kcev"] == 0x10000
    assert res_ctxr.properties["kcrz"] == 0x10000 + expanded.text_exec_size


# ---------------------------------------------------------------------------
# 5. CLI Interface Tests
# ---------------------------------------------------------------------------


def test_cli_check_chip_json(capsys: pytest.CaptureFixture[str]) -> None:
    rc_m4 = mod.main(["check-chip", "0x8132", "--json"])
    assert rc_m4 == 0
    data_m4 = json.loads(capsys.readouterr().out)
    assert data_m4["chip_id"] == 0x8132
    assert data_m4["uses_execute_window"] is True

    rc_m2 = mod.main(["check-chip", "t8112", "--json"])
    assert rc_m2 == 0
    data_m2 = json.loads(capsys.readouterr().out)
    assert data_m2["chip_id"] == 0x8112
    assert data_m2["uses_execute_window"] is False


def test_cli_wrap_and_inspect_roundtrip(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    raw_path = tmp_path / "stage1.bin"
    raw_path.write_bytes(_make_sample_raw(size=0x8200, entry_offset=0x800))

    out_path = tmp_path / "stage1-ctxr.macho"
    rc_wrap = mod.main(
        [
            "wrap",
            str(raw_path),
            str(out_path),
            "--execute-window",
            "--slot-mib",
            "16",
            "--window-mib",
            "128",
            "--json",
        ]
    )
    assert rc_wrap == 0
    wrap_json = json.loads(capsys.readouterr().out)
    assert wrap_json["execute_window"] is True
    assert wrap_json["layout"]["has_text_boot_exec"] is False
    assert wrap_json["layout"]["expected_kcev"] == 0x10000

    rc_inspect = mod.main(["inspect", str(out_path), "--json"])
    assert rc_inspect == 0
    inspect_json = json.loads(capsys.readouterr().out)
    assert inspect_json["layout"]["text_exec_size"] == (16 << 20) + ((2 << 20) - 0x4000) + (128 << 20)
    if shutil.which("kmutil"):
        assert inspect_json["kmutil"]["returncode"] == 0
        assert inspect_json["kmutil"]["properties"]["kcbz"] == 0
        assert inspect_json["kmutil"]["sptm_disabled"] is True

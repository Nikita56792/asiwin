#!/usr/bin/env python3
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

"""Clean-room MIT Mach-O MH_FILESET CTXR execute-window boot object builder.

Apple M4 (T8132/T6040/T6041), M5 (T8142/T6050), and M6 (T8152+) systems on
macOS 26+/27+ enforce a hardware CTXR execute window on secondary CPUs and
activate SPTM whenever a boot object includes ``__TEXT_BOOT_EXEC``
(``kcbz != 0``).

This module wraps raw Stage 1 images (such as ``m1n1`` or ``ASIBOOT0``) into a
valid 64-bit ARM64E kernel ``MH_FILESET`` Mach-O boot object with:

  * ZERO ``__TEXT_BOOT_EXEC`` segment (``kcbz == 0``), so iBoot skips SPTM and
    keeps EL2 + GXF writable.
  * Fully file-backed, 16 KiB (``0x4000``) page-aligned segments
    (``fileoff == vmaddr - va_base``, ``filesize == vmsize``).
  * Sparse CTXR execute-window expansion of ``__TEXT_EXEC`` (default 16 MiB
    Stage 1 slot + 2 MiB alignment margin + 128 MiB execute window) written via
    ``ftruncate`` + ``pwrite`` with readback verification so a ~146 MiB logical
    Mach-O consumes only ~6 MiB of APFS disk blocks and compresses cleanly with
    ``kmutil configure-boot --compress``.
"""

from __future__ import annotations

import argparse
import base64
from dataclasses import asdict, dataclass
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import NamedTuple, Sequence
import uuid

# ---------------------------------------------------------------------------
# Mach-O & Apple Silicon Boot Object Constants
# ---------------------------------------------------------------------------

PAGE_SIZE = 0x4000  # 16 KiB Apple Silicon granule
TEXT_SEGMENT_SIZE = 0x8000
PRELINK_TEXT_SEGMENT_SIZE = 0x8000
TEXT_EXEC_FILEOFF = TEXT_SEGMENT_SIZE + PRELINK_TEXT_SEGMENT_SIZE  # 0x10000

DEFAULT_ENTRY_OFFSET = 0x800
DEFAULT_VA_BASE = 0xFFFFFE0007004000
DEFAULT_SLOT_BYTES = 16 << 20
DEFAULT_WINDOW_BYTES = 128 << 20
DEFAULT_WINDOW_ALIGN = 2 << 20

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E_KERNEL = 0xC0000002

MH_EXECUTE = 2
MH_FILESET = 12
MH_NOUNDEFS = 0x00000001
MH_PIE = 0x00200000

LC_SYMTAB = 0x00000002
LC_UNIXTHREAD = 0x00000005
LC_DYSYMTAB = 0x0000000B
LC_SEGMENT_64 = 0x00000019
LC_UUID = 0x0000001B
LC_CODE_SIGNATURE = 0x0000001D
LC_FUNCTION_STARTS = 0x00000026
LC_DATA_IN_CODE = 0x00000029
LC_BUILD_VERSION = 0x00000032
LC_DYLD_EXPORTS_TRIE = 0x80000033
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_FILESET_ENTRY = 0x80000035

LINKEDIT_DATA_CMDS = frozenset(
    {
        LC_CODE_SIGNATURE,
        LC_FUNCTION_STARTS,
        LC_DATA_IN_CODE,
        LC_DYLD_EXPORTS_TRIE,
        LC_DYLD_CHAINED_FIXUPS,
    }
)

VM_PROT_READ = 0x1
VM_PROT_WRITE = 0x2
VM_PROT_EXECUTE = 0x4
VM_PROT_RW = VM_PROT_READ | VM_PROT_WRITE
VM_PROT_RX = VM_PROT_READ | VM_PROT_EXECUTE

S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400
TEXT_EXEC_SECTION_FLAGS = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS

ARM_THREAD_STATE64 = 6
ARM_THREAD_STATE64_COUNT = 68  # 272 bytes / 4

PLATFORM_MACOS = 1
MACOS_MINOS_15_0_0 = 0x000F0000
MACOS_SDK_15_0_0 = 0x000F0000

DYLD_CHAINED_IMPORT = 1

OUTER_SEGMENT_COUNT = 6
KERNEL_ENTRY_ID = b"com.apple.kernel"

UINT32_MAX = 0xFFFFFFFF
UINT64_MAX = 0xFFFFFFFFFFFFFFFF

MACH_HEADER_64_SIZE = 32
SEGMENT_CMD_64_SIZE = 72
SECTION_64_SIZE = 80

KNOWN_CHIP_NAMES: dict[int, str] = {
    0x8103: "Apple M1 (T8103)",
    0x6000: "Apple M1 Pro (T6000)",
    0x6001: "Apple M1 Max (T6001)",
    0x6002: "Apple M1 Ultra (T6002)",
    0x8112: "Apple M2 (T8112)",
    0x6020: "Apple M2 Pro (T6020)",
    0x6021: "Apple M2 Max (T6021)",
    0x6022: "Apple M2 Ultra (T6022)",
    0x8122: "Apple M3 (T8122)",
    0x6030: "Apple M3 Pro (T6030)",
    0x6031: "Apple M3 Max (T6031)",
    0x6034: "Apple M3 Max 14c (T6034)",
    0x8132: "Apple M4 (T8132)",
    0x6040: "Apple M4 Pro (T6040)",
    0x6041: "Apple M4 Max (T6041)",
    0x8140: "Apple A18 Pro (T8140)",
    0x8142: "Apple M5 (T8142)",
    0x6050: "Apple M5 Pro/Max (T6050)",
    0x8152: "Apple M6 (T8152)",
}

# ---------------------------------------------------------------------------
# Data Structures
# ---------------------------------------------------------------------------


class ExpandedMachO(NamedTuple):
    """Sparse expansion plan for a CTXR execute-window Mach-O boot object.

    Unpacks cleanly as ``(head, zero_hole_len, tail, text_exec_size)`` matching
    ``tuple[bytes, int, bytes, int]``.
    """

    head: bytes
    zero_hole_len: int
    tail: bytes
    text_exec_size: int

    @property
    def growth(self) -> int:
        return self.zero_hole_len

    @property
    def total_size(self) -> int:
        return len(self.head) + self.zero_hole_len + len(self.tail)


@dataclass(frozen=True)
class SparseWriteResult:
    path: str
    logical_size: int
    allocated_bytes: int
    zero_hole_len: int
    head_len: int
    tail_len: int


@dataclass(frozen=True)
class SegmentSummary:
    name: str
    vmaddr: int
    vmsize: int
    fileoff: int
    filesize: int
    maxprot: int
    initprot: int
    nsects: int


@dataclass(frozen=True)
class MachOLayoutReport:
    path: str | None
    logical_size: int
    va_base: int
    entry_pc: int
    x16: int
    expected_kcev: int
    text_exec_vmaddr: int
    text_exec_fileoff: int
    text_exec_size: int
    has_text_boot_exec: bool
    has_data_sptm: bool
    outer_uuid: str
    kernel_uuid: str
    prelink_kcid_matches: bool
    fixups_dataoff: int
    fixups_datasize: int
    outer_segments: tuple[SegmentSummary, ...]
    kernel_segments: tuple[SegmentSummary, ...]


@dataclass(frozen=True)
class KmutilInspectResult:
    returncode: int
    properties: dict[str, int]
    stdout: str
    stderr: str

    @property
    def kcbz(self) -> int | None:
        return self.properties.get("kcbz")

    @property
    def sptm_disabled(self) -> bool:
        return self.returncode == 0 and self.properties.get("kcbz") == 0


# ---------------------------------------------------------------------------
# Chip Execute-Window Detection
# ---------------------------------------------------------------------------


def uses_execute_window(chip_id: int) -> bool:
    """Return True if the Apple Silicon chip enforces a CTXR execute window.

    Returns True for:
      * ``0x8130..0x8FFF`` (T8132 M4, T8140 A18 Pro, T8142 M5, T8152 M6, ...)
      * ``0x6040..0x6FFF`` (T6040 M4 Pro, T6041 M4 Max, T6050 M5 Pro/Max, ...)

    Returns False for M1-M3 (``0x8103``, ``0x8112``, ``0x8122``, ``0x6000..0x6034``)
    and any chip ID outside the M4+ ranges.
    """
    if not isinstance(chip_id, int) or isinstance(chip_id, bool):
        raise TypeError(f"chip_id must be an int, got {type(chip_id).__name__}")
    return (0x8130 <= chip_id <= 0x8FFF) or (0x6040 <= chip_id <= 0x6FFF)


def parse_chip_id(text: str) -> int:
    """Parse a chip ID string like '0x8132', '8132', 't8132', or 'T6041'."""
    cleaned = text.strip()
    if not cleaned:
        raise ValueError("Empty chip ID")
    if cleaned[0] in ("t", "T"):
        cleaned = cleaned[1:]
    if cleaned.lower().startswith("0x"):
        cleaned = cleaned[2:]
    if not cleaned or not re.fullmatch(r"[0-9a-fA-F]+", cleaned):
        raise ValueError(f"Invalid hexadecimal chip ID: {text!r}")
    value = int(cleaned, 16)
    if value < 0 or value > 0xFFFF:
        raise ValueError(f"Chip ID out of 16-bit range: 0x{value:X}")
    return value


def align_up(value: int, alignment: int) -> int:
    """Round non-negative ``value`` up to a multiple of power-of-two ``alignment``."""
    if value < 0:
        raise ValueError(f"value must be non-negative, got {value}")
    if alignment <= 0 or (alignment & (alignment - 1)) != 0:
        raise ValueError(f"alignment must be a positive power of two, got {alignment}")
    return (value + alignment - 1) & ~(alignment - 1)


# ---------------------------------------------------------------------------
# Low-Level Mach-O Packing Helpers
# ---------------------------------------------------------------------------


def _pad16(name: bytes) -> bytes:
    if len(name) > 16:
        raise ValueError(f"Mach-O name exceeds 16 bytes: {name!r}")
    return name.ljust(16, b"\x00")


def _pack_segment_64(
    segname: bytes,
    vmaddr: int,
    vmsize: int,
    fileoff: int,
    filesize: int,
    maxprot: int,
    initprot: int,
    sections: Sequence[dict[str, int | bytes]] = (),
    flags: int = 0,
) -> bytes:
    cmdsize = SEGMENT_CMD_64_SIZE + SECTION_64_SIZE * len(sections)
    parts = [
        struct.pack(
            "<II16sQQQQIIII",
            LC_SEGMENT_64,
            cmdsize,
            _pad16(segname),
            vmaddr,
            vmsize,
            fileoff,
            filesize,
            maxprot,
            initprot,
            len(sections),
            flags,
        )
    ]
    for sec in sections:
        sec_offset = int(sec["offset"])
        if sec_offset > UINT32_MAX:
            raise ValueError(f"section offset 0x{sec_offset:x} exceeds uint32 range")
        parts.append(
            struct.pack(
                "<16s16sQQIIIIIIII",
                _pad16(bytes(sec["sectname"])),
                _pad16(bytes(sec["segname"])),
                int(sec["addr"]),
                int(sec["size"]),
                sec_offset,
                int(sec.get("align", 14)),
                int(sec.get("reloff", 0)),
                int(sec.get("nreloc", 0)),
                int(sec.get("flags", 0)),
                0,
                0,
                0,
            )
        )
    return b"".join(parts)


def _pack_uuid(digest16: bytes) -> bytes:
    if len(digest16) != 16:
        raise ValueError(f"UUID must be 16 bytes, got {len(digest16)}")
    return struct.pack("<II", LC_UUID, 24) + digest16


def _pack_build_version(
    platform: int = PLATFORM_MACOS,
    minos: int = MACOS_MINOS_15_0_0,
    sdk: int = MACOS_SDK_15_0_0,
) -> bytes:
    return struct.pack("<IIIIII", LC_BUILD_VERSION, 24, platform, minos, sdk, 0)


def _pack_unixthread_arm64(pc: int, x16: int) -> bytes:
    regs = [0] * 29
    regs[16] = x16
    state = struct.pack("<29QQQQQII", *regs, 0, 0, 0, pc, 0, 0)
    assert len(state) == ARM_THREAD_STATE64_COUNT * 4
    return struct.pack(
        "<IIII",
        LC_UNIXTHREAD,
        16 + len(state),
        ARM_THREAD_STATE64,
        ARM_THREAD_STATE64_COUNT,
    ) + state


def _pack_fileset_entry(vmaddr: int, fileoff: int, entry_id: bytes) -> bytes:
    raw_name = entry_id + b"\x00"
    cmdsize = align_up(32 + len(raw_name), 8)
    padded_name = raw_name.ljust(cmdsize - 32, b"\x00")
    return struct.pack("<IIQQII", LC_FILESET_ENTRY, cmdsize, vmaddr, fileoff, 32, 0) + padded_name


def _pack_linkedit_data(cmd: int, dataoff: int, datasize: int) -> bytes:
    if dataoff > UINT32_MAX or datasize > UINT32_MAX:
        raise ValueError(
            f"linkedit data range (off=0x{dataoff:x}, size=0x{datasize:x}) exceeds uint32"
        )
    return struct.pack("<IIII", cmd, 16, dataoff, datasize)


def _pack_empty_symtab() -> bytes:
    return struct.pack("<IIIIII", LC_SYMTAB, 24, 0, 0, 0, 0)


def _pack_empty_dysymtab() -> bytes:
    return struct.pack("<II" + "I" * 18, LC_DYSYMTAB, 80, *([0] * 18))


def _pack_empty_chained_fixups(seg_count: int) -> bytes:
    """Build a valid empty dyld_chained_fixups_header payload with zero starts."""
    starts_offset = 32
    starts = struct.pack("<I" + "I" * seg_count, seg_count, *([0] * seg_count))
    imports_offset = align_up(starts_offset + len(starts), 8)
    symbols_offset = imports_offset
    header = struct.pack(
        "<IIIIIII",
        0,  # fixups_version
        starts_offset,
        imports_offset,
        symbols_offset,
        0,  # imports_count
        DYLD_CHAINED_IMPORT,
        0,  # symbols_format (uncompressed)
    )
    payload = header.ljust(starts_offset, b"\x00") + starts
    payload = payload.ljust(symbols_offset, b"\x00") + (b"\x00" * 8)
    return payload


def _build_prelink_info_plist(kcid_uuid16: bytes) -> bytes:
    """Build deterministic Apple XML plist for __PRELINK_INFO,__info.

    Identical byte-for-byte between Python and Swift implementations.
    """
    if len(kcid_uuid16) != 16:
        raise ValueError(f"kcid_uuid16 must be 16 bytes, got {len(kcid_uuid16)}")
    b64 = base64.b64encode(kcid_uuid16).decode("ascii")
    xml = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        '<plist version="1.0">\n'
        "<dict>\n"
        "\t<key>_PrelinkInfoDictionary</key>\n"
        "\t<array/>\n"
        "\t<key>_PrelinkKCID</key>\n"
        "\t<data>\n"
        f"\t{b64}\n"
        "\t</data>\n"
        "</dict>\n"
        "</plist>\n"
    )
    return xml.encode("utf-8")


# ---------------------------------------------------------------------------
# Core Wrapping & Execute-Window Expansion
# ---------------------------------------------------------------------------


def wrap_raw_to_macho(
    raw: bytes,
    entry_offset: int = DEFAULT_ENTRY_OFFSET,
    va_base: int = DEFAULT_VA_BASE,
) -> bytes:
    """Wrap a raw ARM64 Stage 1 binary into an Apple MH_FILESET Mach-O boot object.

    The produced Mach-O intentionally omits ``__TEXT_BOOT_EXEC`` and
    ``__DATA_SPTM`` so ``kmutil`` computes ``kcbz == 0`` and iBoot skips SPTM.
    Every segment is 16 KiB aligned and fully file-backed with
    ``fileoff == vmaddr - va_base`` and ``filesize == vmsize``.
    """
    if not isinstance(raw, (bytes, bytearray, memoryview)):
        raise TypeError("raw must be bytes-like")
    raw_bytes = bytes(raw)
    if len(raw_bytes) == 0:
        raise ValueError("raw payload must not be empty")
    if entry_offset < 0 or entry_offset >= len(raw_bytes):
        raise ValueError(
            f"entry_offset 0x{entry_offset:x} out of range for payload length 0x{len(raw_bytes):x}"
        )
    if entry_offset % 4 != 0:
        raise ValueError(f"entry_offset 0x{entry_offset:x} must be 4-byte instruction aligned")
    if va_base < 0 or va_base > UINT64_MAX or (va_base % PAGE_SIZE) != 0:
        raise ValueError(f"va_base 0x{va_base:x} must be a 16 KiB-aligned uint64")

    text_off = 0
    text_sz = TEXT_SEGMENT_SIZE
    prelink_text_off = text_off + text_sz  # 0x8000
    prelink_text_sz = PRELINK_TEXT_SEGMENT_SIZE
    text_exec_off = prelink_text_off + prelink_text_sz  # 0x10000
    text_exec_sz = align_up(len(raw_bytes), PAGE_SIZE)
    prelink_info_off = text_exec_off + text_exec_sz
    prelink_info_sz = PAGE_SIZE
    data_off = prelink_info_off + prelink_info_sz
    data_sz = PAGE_SIZE
    linkedit_off = data_off + data_sz
    linkedit_sz = PAGE_SIZE
    total_size = linkedit_off + linkedit_sz

    if total_size > UINT32_MAX:
        raise ValueError(f"Unpadded Mach-O size 0x{total_size:x} exceeds uint32 section offset limit")
    if va_base + total_size > UINT64_MAX + 1:
        raise ValueError("va_base + total_size overflows 64-bit virtual address space")

    image_va = va_base + text_exec_off
    entry_pc = image_va + entry_offset

    outer_uuid = hashlib.sha256(raw_bytes).digest()[:16]
    kernel_uuid = hashlib.sha256(b"com.apple.kernel:" + raw_bytes).digest()[:16]

    prelink_info_xml = _build_prelink_info_plist(outer_uuid)
    if len(prelink_info_xml) > prelink_info_sz:
        raise ValueError("Serialized __PRELINK_INFO plist exceeds 16 KiB segment")

    fixups_blob = _pack_empty_chained_fixups(OUTER_SEGMENT_COUNT)
    if len(fixups_blob) > linkedit_sz:
        raise ValueError("Chained fixups blob exceeds __LINKEDIT size")

    outer_cmds = [
        _pack_uuid(outer_uuid),
        _pack_build_version(PLATFORM_MACOS, MACOS_MINOS_15_0_0, MACOS_SDK_15_0_0),
        _pack_unixthread_arm64(pc=entry_pc, x16=image_va),
        _pack_linkedit_data(LC_DYLD_CHAINED_FIXUPS, linkedit_off, len(fixups_blob)),
        _pack_segment_64(
            b"__TEXT",
            va_base + text_off,
            text_sz,
            text_off,
            text_sz,
            VM_PROT_READ,
            VM_PROT_READ,
        ),
        _pack_segment_64(
            b"__PRELINK_TEXT",
            va_base + prelink_text_off,
            prelink_text_sz,
            prelink_text_off,
            prelink_text_sz,
            VM_PROT_READ,
            VM_PROT_READ,
            sections=[
                {
                    "sectname": b"__text",
                    "segname": b"__PRELINK_TEXT",
                    "addr": va_base + prelink_text_off,
                    "size": prelink_text_sz,
                    "offset": prelink_text_off,
                    "align": 14,
                    "flags": TEXT_EXEC_SECTION_FLAGS,
                }
            ],
        ),
        _pack_segment_64(
            b"__TEXT_EXEC",
            va_base + text_exec_off,
            text_exec_sz,
            text_exec_off,
            text_exec_sz,
            VM_PROT_RX,
            VM_PROT_RX,
            sections=[
                {
                    "sectname": b"__text",
                    "segname": b"__TEXT_EXEC",
                    "addr": va_base + text_exec_off,
                    "size": text_exec_sz,
                    "offset": text_exec_off,
                    "align": 14,
                    "flags": TEXT_EXEC_SECTION_FLAGS,
                }
            ],
        ),
        _pack_segment_64(
            b"__PRELINK_INFO",
            va_base + prelink_info_off,
            prelink_info_sz,
            prelink_info_off,
            prelink_info_sz,
            VM_PROT_RW,
            VM_PROT_RW,
            sections=[
                {
                    "sectname": b"__info",
                    "segname": b"__PRELINK_INFO",
                    "addr": va_base + prelink_info_off,
                    "size": len(prelink_info_xml),
                    "offset": prelink_info_off,
                    "align": 0,
                    "flags": 0,
                }
            ],
        ),
        _pack_segment_64(
            b"__DATA",
            va_base + data_off,
            data_sz,
            data_off,
            data_sz,
            VM_PROT_RW,
            VM_PROT_RW,
        ),
        _pack_segment_64(
            b"__LINKEDIT",
            va_base + linkedit_off,
            linkedit_sz,
            linkedit_off,
            linkedit_sz,
            VM_PROT_READ,
            VM_PROT_READ,
        ),
        _pack_fileset_entry(va_base + prelink_text_off, prelink_text_off, KERNEL_ENTRY_ID),
    ]
    outer_cmd_bytes = b"".join(outer_cmds)
    outer_header = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        CPU_SUBTYPE_ARM64E_KERNEL,
        MH_FILESET,
        len(outer_cmds),
        len(outer_cmd_bytes),
        0,
        0,
    )
    if len(outer_header) + len(outer_cmd_bytes) > text_sz:
        raise ValueError("Outer Mach-O load commands exceed __TEXT segment")

    inner_cmds = [
        _pack_segment_64(
            b"__TEXT",
            va_base + prelink_text_off,
            prelink_text_sz,
            prelink_text_off,
            prelink_text_sz,
            VM_PROT_READ,
            VM_PROT_READ,
        ),
        _pack_segment_64(
            b"__TEXT_EXEC",
            va_base + text_exec_off,
            text_exec_sz,
            text_exec_off,
            text_exec_sz,
            VM_PROT_RX,
            VM_PROT_RX,
            sections=[
                {
                    "sectname": b"__text",
                    "segname": b"__TEXT_EXEC",
                    "addr": va_base + text_exec_off,
                    "size": text_exec_sz,
                    "offset": text_exec_off,
                    "align": 14,
                    "flags": TEXT_EXEC_SECTION_FLAGS,
                }
            ],
        ),
        _pack_segment_64(
            b"__DATA",
            va_base + data_off,
            data_sz,
            data_off,
            data_sz,
            VM_PROT_RW,
            VM_PROT_RW,
        ),
        _pack_segment_64(
            b"__LINKEDIT",
            va_base + linkedit_off,
            linkedit_sz,
            linkedit_off,
            linkedit_sz,
            VM_PROT_READ,
            VM_PROT_READ,
        ),
        _pack_uuid(kernel_uuid),
        _pack_build_version(PLATFORM_MACOS, MACOS_MINOS_15_0_0, MACOS_SDK_15_0_0),
        _pack_unixthread_arm64(pc=entry_pc, x16=image_va),
        _pack_empty_symtab(),
        _pack_empty_dysymtab(),
    ]
    inner_cmd_bytes = b"".join(inner_cmds)
    inner_header = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        CPU_SUBTYPE_ARM64E_KERNEL,
        MH_EXECUTE,
        len(inner_cmds),
        len(inner_cmd_bytes),
        MH_NOUNDEFS | MH_PIE,
        0,
    )
    if len(inner_header) + len(inner_cmd_bytes) > prelink_text_sz:
        raise ValueError("Inner com.apple.kernel load commands exceed __PRELINK_TEXT segment")

    image = bytearray(total_size)
    image[text_off : text_off + len(outer_header) + len(outer_cmd_bytes)] = (
        outer_header + outer_cmd_bytes
    )
    image[
        prelink_text_off : prelink_text_off + len(inner_header) + len(inner_cmd_bytes)
    ] = inner_header + inner_cmd_bytes
    image[text_exec_off : text_exec_off + len(raw_bytes)] = raw_bytes
    image[prelink_info_off : prelink_info_off + len(prelink_info_xml)] = prelink_info_xml
    image[linkedit_off : linkedit_off + len(fixups_blob)] = fixups_blob
    return bytes(image)


def _find_outer_text_exec(macho: bytes) -> tuple[int, int, int, int]:
    """Return (vmaddr, vmsize, fileoff, filesize) of outer __TEXT_EXEC segment."""
    if len(macho) < MACH_HEADER_64_SIZE:
        raise ValueError("Input too small to contain a 64-bit Mach-O header")
    magic, cputype, _cpusubtype, filetype, ncmds, sizeofcmds, _flags, _reserved = (
        struct.unpack_from("<IIIIIIII", macho, 0)
    )
    if magic != MH_MAGIC_64:
        raise ValueError(f"Expected MH_MAGIC_64 (0x{MH_MAGIC_64:x}), got 0x{magic:x}")
    if cputype != CPU_TYPE_ARM64:
        raise ValueError(f"Expected CPU_TYPE_ARM64 (0x{CPU_TYPE_ARM64:x}), got 0x{cputype:x}")
    if filetype != MH_FILESET:
        raise ValueError(f"Expected MH_FILESET ({MH_FILESET}), got {filetype}")
    if MACH_HEADER_64_SIZE + sizeofcmds > len(macho):
        raise ValueError("Mach-O load commands extend past end of buffer")

    pos = MACH_HEADER_64_SIZE
    end_cmds = pos + sizeofcmds
    found_text_exec: tuple[int, int, int, int] | None = None

    for _ in range(ncmds):
        if pos + 8 > end_cmds:
            raise ValueError("Truncated load command header")
        cmd, cmdsize = struct.unpack_from("<II", macho, pos)
        if cmdsize < 8 or (cmdsize % 4) != 0 or pos + cmdsize > end_cmds:
            raise ValueError(f"Invalid load command size {cmdsize} at offset 0x{pos:x}")
        if cmd == LC_SEGMENT_64:
            if cmdsize < SEGMENT_CMD_64_SIZE:
                raise ValueError("Truncated LC_SEGMENT_64 command")
            segname = macho[pos + 8 : pos + 24].split(b"\x00", 1)[0]
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", macho, pos + 24)
            if segname == b"__TEXT_BOOT_EXEC":
                raise ValueError("Refusing to expand Mach-O containing __TEXT_BOOT_EXEC (kcbz != 0)")
            if segname == b"__TEXT_EXEC":
                found_text_exec = (vmaddr, vmsize, fileoff, filesize)
        pos += cmdsize

    if found_text_exec is None:
        raise ValueError("Outer MH_FILESET does not contain a __TEXT_EXEC segment")
    return found_text_exec


def _patch_macho_for_growth(
    buf: bytearray,
    header_offset: int,
    orig_text_exec_end: int,
    growth: int,
    visited_headers: set[int],
) -> None:
    """Recursively expand __TEXT_EXEC and shift subsequent structures in-place."""
    if header_offset in visited_headers:
        return
    visited_headers.add(header_offset)

    if header_offset + MACH_HEADER_64_SIZE > len(buf):
        raise ValueError(f"Mach-O header at 0x{header_offset:x} out of bounds")

    magic, _cputype, _cpusubtype, _filetype, ncmds, sizeofcmds, _flags, _reserved = (
        struct.unpack_from("<IIIIIIII", buf, header_offset)
    )
    if magic != MH_MAGIC_64:
        raise ValueError(f"Invalid Mach-O magic 0x{magic:x} at 0x{header_offset:x}")

    pos = header_offset + MACH_HEADER_64_SIZE
    end_cmds = pos + sizeofcmds
    if end_cmds > len(buf):
        raise ValueError(f"Load commands at 0x{header_offset:x} extend past head buffer")

    nested_header_offsets: list[int] = []

    for _ in range(ncmds):
        if pos + 8 > end_cmds:
            raise ValueError(f"Truncated load command at 0x{pos:x}")
        cmd, cmdsize = struct.unpack_from("<II", buf, pos)
        if cmdsize < 8 or pos + cmdsize > end_cmds:
            raise ValueError(f"Invalid load command size {cmdsize} at 0x{pos:x}")

        if cmd == LC_SEGMENT_64:
            if cmdsize < SEGMENT_CMD_64_SIZE:
                raise ValueError(f"Truncated LC_SEGMENT_64 at 0x{pos:x}")
            segname = bytes(buf[pos + 8 : pos + 24]).split(b"\x00", 1)[0]
            if segname == b"__TEXT_BOOT_EXEC":
                raise ValueError(
                    f"Refusing to expand Mach-O containing __TEXT_BOOT_EXEC at 0x{header_offset:x}"
                )
            vmaddr, vmsize, fileoff, filesize, _maxprot, _initprot, nsects, _sflags = (
                struct.unpack_from("<QQQQIIII", buf, pos + 24)
            )
            if SEGMENT_CMD_64_SIZE + nsects * SECTION_64_SIZE > cmdsize:
                raise ValueError(f"Invalid section count {nsects} in {segname!r}")

            if segname == b"__TEXT_EXEC":
                new_vmsize = vmsize + growth
                new_filesize = filesize + growth
                if vmaddr + new_vmsize > UINT64_MAX + 1:
                    raise ValueError("__TEXT_EXEC vmaddr + vmsize overflows uint64")
                struct.pack_into("<QQQQ", buf, pos + 24, vmaddr, new_vmsize, fileoff, new_filesize)

                sec_pos = pos + SEGMENT_CMD_64_SIZE
                for _ in range(nsects):
                    sectname = bytes(buf[sec_pos : sec_pos + 16]).split(b"\x00", 1)[0]
                    saddr, ssize, _soff = struct.unpack_from("<QQI", buf, sec_pos + 32)
                    if sectname == b"__text":
                        new_ssize = ssize + growth
                        if saddr + new_ssize > vmaddr + new_vmsize:
                            raise ValueError("__TEXT_EXEC,__text section overflows segment")
                        struct.pack_into("<Q", buf, sec_pos + 40, new_ssize)
                    sec_pos += SECTION_64_SIZE
            elif fileoff >= orig_text_exec_end:
                new_vmaddr = vmaddr + growth
                new_fileoff = fileoff + growth
                if new_vmaddr + vmsize > UINT64_MAX + 1:
                    raise ValueError(f"Shifted segment {segname!r} overflows uint64 VA")
                struct.pack_into("<QQQQ", buf, pos + 24, new_vmaddr, vmsize, new_fileoff, filesize)

                sec_pos = pos + SEGMENT_CMD_64_SIZE
                for _ in range(nsects):
                    saddr, _ssize, soff = struct.unpack_from("<QQI", buf, sec_pos + 32)
                    struct.pack_into("<Q", buf, sec_pos + 32, saddr + growth)
                    if soff != 0:
                        new_soff = soff + growth
                        if new_soff > UINT32_MAX:
                            raise ValueError(
                                f"Shifted section offset 0x{new_soff:x} exceeds uint32 range"
                            )
                        struct.pack_into("<I", buf, sec_pos + 48, new_soff)
                    sec_pos += SECTION_64_SIZE

        elif cmd in LINKEDIT_DATA_CMDS:
            dataoff, datasize = struct.unpack_from("<II", buf, pos + 8)
            if dataoff != 0 and dataoff >= orig_text_exec_end:
                new_dataoff = dataoff + growth
                if new_dataoff > UINT32_MAX:
                    raise ValueError(
                        f"Shifted linkedit dataoff 0x{new_dataoff:x} exceeds uint32 range"
                    )
                struct.pack_into("<II", buf, pos + 8, new_dataoff, datasize)

        elif cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", buf, pos + 8)
            if symoff != 0 and symoff >= orig_text_exec_end:
                new_symoff = symoff + growth
                if new_symoff > UINT32_MAX:
                    raise ValueError(f"Shifted symoff 0x{new_symoff:x} exceeds uint32 range")
                symoff = new_symoff
            if stroff != 0 and stroff >= orig_text_exec_end:
                new_stroff = stroff + growth
                if new_stroff > UINT32_MAX:
                    raise ValueError(f"Shifted stroff 0x{new_stroff:x} exceeds uint32 range")
                stroff = new_stroff
            struct.pack_into("<IIII", buf, pos + 8, symoff, nsyms, stroff, strsize)

        elif cmd == LC_DYSYMTAB:
            # Offset fields in dysymtab_command (byte offsets from start of command):
            # tocoff(32), modtaboff(40), extrefsymoff(48), indirectsymoff(56), extreloff(64), locreloff(72)
            for field_off in (32, 40, 48, 56, 64, 72):
                val = struct.unpack_from("<I", buf, pos + field_off)[0]
                if val != 0 and val >= orig_text_exec_end:
                    new_val = val + growth
                    if new_val > UINT32_MAX:
                        raise ValueError(
                            f"Shifted dysymtab offset 0x{new_val:x} exceeds uint32 range"
                        )
                    struct.pack_into("<I", buf, pos + field_off, new_val)

        elif cmd == LC_FILESET_ENTRY:
            evmaddr, efileoff = struct.unpack_from("<QQ", buf, pos + 8)
            if efileoff >= orig_text_exec_end:
                struct.pack_into("<QQ", buf, pos + 8, evmaddr + growth, efileoff + growth)
            else:
                nested_header_offsets.append(efileoff)

        pos += cmdsize

    for nested_off in nested_header_offsets:
        _patch_macho_for_growth(buf, nested_off, orig_text_exec_end, growth, visited_headers)


def expand_execute_window(
    macho: bytes,
    slot_bytes: int = DEFAULT_SLOT_BYTES,
    window_bytes: int = DEFAULT_WINDOW_BYTES,
    window_align: int = DEFAULT_WINDOW_ALIGN,
) -> ExpandedMachO:
    """Expand ``__TEXT_EXEC`` to reserve an aligned CTXR execute window.

    Expands ``__TEXT_EXEC`` (``vmsize``/``filesize`` and its ``__text`` section)
    to cover ``slot_bytes + (window_align - 0x4000) + window_bytes``, shifting
    all subsequent segments (``__PRELINK_INFO``, ``__DATA``, ``__LINKEDIT``),
    their sections, and ``LC_DYLD_CHAINED_FIXUPS.dataoff`` in BOTH outer
    ``MH_FILESET`` and inner ``com.apple.kernel`` Mach-O headers.

    Returns ``ExpandedMachO(head, zero_hole_len, tail, text_exec_size)`` which
    is a ``tuple[bytes, int, bytes, int]``.
    """
    if not isinstance(macho, (bytes, bytearray, memoryview)):
        raise TypeError("macho must be bytes-like")
    macho_bytes = bytes(macho)

    if slot_bytes <= 0 or (slot_bytes % PAGE_SIZE) != 0:
        raise ValueError(f"slot_bytes (0x{slot_bytes:x}) must be a positive 16 KiB multiple")
    if window_bytes < 0 or (window_bytes % PAGE_SIZE) != 0:
        raise ValueError(f"window_bytes (0x{window_bytes:x}) must be a non-negative 16 KiB multiple")
    if (
        window_align < PAGE_SIZE
        or (window_align & (window_align - 1)) != 0
        or (window_align % PAGE_SIZE) != 0
    ):
        raise ValueError(
            f"window_align (0x{window_align:x}) must be a power of two >= 0x{PAGE_SIZE:x}"
        )

    _te_vmaddr, te_vmsize, te_fileoff, te_filesize = _find_outer_text_exec(macho_bytes)
    if te_vmsize != te_filesize:
        raise ValueError(
            f"__TEXT_EXEC must be fully file-backed (vmsize=0x{te_vmsize:x} != filesize=0x{te_filesize:x})"
        )
    if (te_fileoff % PAGE_SIZE) != 0 or (te_filesize % PAGE_SIZE) != 0:
        raise ValueError("__TEXT_EXEC fileoff and filesize must be 16 KiB aligned")

    orig_text_exec_end = te_fileoff + te_filesize
    if orig_text_exec_end > len(macho_bytes):
        raise ValueError("__TEXT_EXEC extends past end of Mach-O buffer")

    target_text_exec_size = align_up(
        slot_bytes + (window_align - PAGE_SIZE) + window_bytes,
        PAGE_SIZE,
    )
    growth = max(0, target_text_exec_size - te_filesize)
    new_text_exec_size = te_filesize + growth

    if len(macho_bytes) + growth > UINT32_MAX:
        raise ValueError(
            f"Expanded Mach-O total size 0x{len(macho_bytes) + growth:x} exceeds uint32 offset limit"
        )

    head = bytearray(macho_bytes[:orig_text_exec_end])
    tail = macho_bytes[orig_text_exec_end:]

    if growth > 0:
        _patch_macho_for_growth(head, 0, orig_text_exec_end, growth, set())

    return ExpandedMachO(
        head=bytes(head),
        zero_hole_len=growth,
        tail=tail,
        text_exec_size=new_text_exec_size,
    )


# ---------------------------------------------------------------------------
# Sparse File Writer with Readback Verification
# ---------------------------------------------------------------------------


def _pwrite_all(fd: int, data: bytes, offset: int) -> None:
    view = memoryview(data)
    written = 0
    total = len(data)
    while written < total:
        n = os.pwrite(fd, view[written:], offset + written)
        if n <= 0:
            raise OSError(f"os.pwrite returned {n} at offset {offset + written}")
        written += n


def _pread_exact(fd: int, length: int, offset: int) -> bytes:
    chunks: list[bytes] = []
    remaining = length
    cur = offset
    while remaining > 0:
        chunk = os.pread(fd, min(remaining, 1 << 20), cur)
        if not chunk:
            raise OSError(
                f"Unexpected EOF during readback verification at offset {cur} (remaining {remaining})"
            )
        chunks.append(chunk)
        cur += len(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def write_sparse_macho(
    path: str | os.PathLike[str],
    head: bytes,
    zero_hole_len: int,
    tail: bytes,
) -> SparseWriteResult:
    """Write ``head + (0x00 * zero_hole_len) + tail`` as a sparse file with verification.

    Uses atomic temporary file creation + ``ftruncate`` + ``pwrite`` so the
    expanded zero hole occupies zero disk blocks on APFS/sparse-capable
    filesystems, then performs ``pread`` readback verification on ``head``,
    zero-hole boundaries, and ``tail`` before atomically replacing ``path``.
    """
    if zero_hole_len < 0:
        raise ValueError(f"zero_hole_len must be non-negative, got {zero_hole_len}")

    out_path = Path(path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    total_size = len(head) + zero_hole_len + len(tail)
    tail_offset = len(head) + zero_hole_len

    tmp_fd, tmp_name = tempfile.mkstemp(
        prefix=f".{out_path.name}.",
        suffix=".tmp",
        dir=str(out_path.parent),
    )
    tmp_path = Path(tmp_name)
    try:
        os.fchmod(tmp_fd, 0o644)
        os.ftruncate(tmp_fd, total_size)
        _pwrite_all(tmp_fd, head, 0)
        if tail:
            _pwrite_all(tmp_fd, tail, tail_offset)
        os.fsync(tmp_fd)

        # Readback verification
        st = os.fstat(tmp_fd)
        if st.st_size != total_size:
            raise IOError(
                f"Sparse write size mismatch: expected {total_size}, got {st.st_size}"
            )
        if _pread_exact(tmp_fd, len(head), 0) != head:
            raise IOError("Sparse write readback verification failed for head region")
        if tail and _pread_exact(tmp_fd, len(tail), tail_offset) != tail:
            raise IOError("Sparse write readback verification failed for tail region")
        if zero_hole_len > 0:
            probe_len = min(4096, zero_hole_len)
            probe_offsets = {
                len(head),
                len(head) + (zero_hole_len // 2) - (probe_len // 2),
                tail_offset - probe_len,
            }
            zeros = b"\x00" * probe_len
            for poff in sorted(probe_offsets):
                poff = max(len(head), min(poff, tail_offset - probe_len))
                if _pread_exact(tmp_fd, probe_len, poff) != zeros:
                    raise IOError(
                        f"Sparse hole readback verification failed at offset 0x{poff:x}"
                    )

        allocated_bytes = st.st_blocks * 512
        os.close(tmp_fd)
        tmp_fd = -1
        os.replace(tmp_path, out_path)
    except Exception:
        if tmp_fd >= 0:
            try:
                os.close(tmp_fd)
            except OSError:
                pass
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise

    return SparseWriteResult(
        path=str(out_path),
        logical_size=total_size,
        allocated_bytes=allocated_bytes,
        zero_hole_len=zero_hole_len,
        head_len=len(head),
        tail_len=len(tail),
    )


# ---------------------------------------------------------------------------
# Layout Validator & kmutil Integration
# ---------------------------------------------------------------------------


def _parse_macho_header_from_slice(
    buf: bytes,
    header_offset: int,
    expected_filetype: int,
) -> dict[str, object]:
    if header_offset + MACH_HEADER_64_SIZE > len(buf):
        raise ValueError(f"Mach-O header at 0x{header_offset:x} out of range")
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _res = struct.unpack_from(
        "<IIIIIIII", buf, header_offset
    )
    if magic != MH_MAGIC_64:
        raise ValueError(f"Invalid magic 0x{magic:x} at 0x{header_offset:x}")
    if cputype != CPU_TYPE_ARM64:
        raise ValueError(f"Invalid cputype 0x{cputype:x} at 0x{header_offset:x}")
    if cpusubtype != CPU_SUBTYPE_ARM64E_KERNEL:
        raise ValueError(
            f"Expected CPU_SUBTYPE_ARM64E_KERNEL (0x{CPU_SUBTYPE_ARM64E_KERNEL:x}), got 0x{cpusubtype:x}"
        )
    if filetype != expected_filetype:
        raise ValueError(f"Expected filetype {expected_filetype}, got {filetype}")

    pos = header_offset + MACH_HEADER_64_SIZE
    end_cmds = pos + sizeofcmds
    if end_cmds > len(buf):
        raise ValueError(f"Load commands at 0x{header_offset:x} extend past header slice")

    segments: list[SegmentSummary] = []
    sections: dict[tuple[str, str], tuple[int, int, int, int]] = {}
    fileset_entries: dict[str, tuple[int, int]] = {}
    uuid_bytes: bytes | None = None
    entry_pc: int | None = None
    x16: int | None = None
    fixups: tuple[int, int] | None = None

    for _ in range(ncmds):
        if pos + 8 > end_cmds:
            raise ValueError(f"Truncated load command at 0x{pos:x}")
        cmd, cmdsize = struct.unpack_from("<II", buf, pos)
        if cmdsize < 8 or pos + cmdsize > end_cmds:
            raise ValueError(f"Invalid load command size {cmdsize} at 0x{pos:x}")

        if cmd == LC_SEGMENT_64:
            segname = buf[pos + 8 : pos + 24].split(b"\x00", 1)[0].decode("ascii", errors="replace")
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, _sflags = (
                struct.unpack_from("<QQQQIIII", buf, pos + 24)
            )
            segments.append(
                SegmentSummary(
                    name=segname,
                    vmaddr=vmaddr,
                    vmsize=vmsize,
                    fileoff=fileoff,
                    filesize=filesize,
                    maxprot=maxprot,
                    initprot=initprot,
                    nsects=nsects,
                )
            )
            sec_pos = pos + SEGMENT_CMD_64_SIZE
            for _ in range(nsects):
                sectname = (
                    buf[sec_pos : sec_pos + 16].split(b"\x00", 1)[0].decode("ascii", errors="replace")
                )
                saddr, ssize, soff, _salign, _reloff, _nreloc, sflags = struct.unpack_from(
                    "<QQIIIII", buf, sec_pos + 32
                )
                sections[(segname, sectname)] = (saddr, ssize, soff, sflags)
                sec_pos += SECTION_64_SIZE

        elif cmd == LC_UUID:
            if cmdsize != 24:
                raise ValueError(f"Invalid LC_UUID cmdsize {cmdsize}")
            uuid_bytes = buf[pos + 8 : pos + 24]

        elif cmd == LC_UNIXTHREAD:
            if cmdsize < 16 + ARM_THREAD_STATE64_COUNT * 4:
                raise ValueError(f"Truncated LC_UNIXTHREAD cmdsize {cmdsize}")
            flavor, count = struct.unpack_from("<II", buf, pos + 8)
            if flavor != ARM_THREAD_STATE64 or count != ARM_THREAD_STATE64_COUNT:
                raise ValueError(
                    f"Unexpected LC_UNIXTHREAD flavor={flavor}, count={count}"
                )
            x16 = struct.unpack_from("<Q", buf, pos + 16 + 16 * 8)[0]
            entry_pc = struct.unpack_from("<Q", buf, pos + 16 + 32 * 8)[0]

        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            fixups = struct.unpack_from("<II", buf, pos + 8)

        elif cmd == LC_FILESET_ENTRY:
            evmaddr, efileoff, str_off, _reserved = struct.unpack_from("<QQII", buf, pos + 8)
            name_raw = buf[pos + str_off : pos + cmdsize].split(b"\x00", 1)[0]
            fileset_entries[name_raw.decode("ascii", errors="replace")] = (evmaddr, efileoff)

        pos += cmdsize

    return {
        "flags": flags,
        "segments": segments,
        "sections": sections,
        "fileset_entries": fileset_entries,
        "uuid": uuid_bytes,
        "entry_pc": entry_pc,
        "x16": x16,
        "fixups": fixups,
    }


def validate_macho_layout(source: str | os.PathLike[str] | bytes) -> MachOLayoutReport:
    """Validate an M4/M5/M6 MH_FILESET Mach-O boot object without reading zero holes.

    Works on either an in-memory ``bytes`` object or a sparse file path.
    Raises ``ValueError`` if any structural or CTXR/SPTM invariant is violated.
    """
    if isinstance(source, (bytes, bytearray, memoryview)):
        raw_mem = bytes(source)
        path_str: str | None = None
        logical_size = len(raw_mem)

        def read_range(offset: int, length: int) -> bytes:
            if offset < 0 or offset + length > logical_size:
                raise ValueError(
                    f"Read range [0x{offset:x}, 0x{offset + length:x}) exceeds size 0x{logical_size:x}"
                )
            return raw_mem[offset : offset + length]

        return _validate_with_reader(path_str, logical_size, read_range)

    file_path = Path(source)
    logical_size = file_path.stat().st_size
    with file_path.open("rb") as fh:

        def read_range(offset: int, length: int) -> bytes:
            if offset < 0 or offset + length > logical_size:
                raise ValueError(
                    f"Read range [0x{offset:x}, 0x{offset + length:x}) exceeds file size 0x{logical_size:x}"
                )
            fh.seek(offset)
            data = fh.read(length)
            if len(data) != length:
                raise ValueError(f"Short read at 0x{offset:x}: expected {length}, got {len(data)}")
            return data

        return _validate_with_reader(str(file_path), logical_size, read_range)


def _validate_with_reader(
    path_str: str | None,
    logical_size: int,
    read_range,
) -> MachOLayoutReport:
    if logical_size < TEXT_EXEC_FILEOFF:
        raise ValueError(f"Mach-O too small ({logical_size} bytes)")

    headers_region = read_range(0, TEXT_EXEC_FILEOFF)
    outer = _parse_macho_header_from_slice(headers_region, 0, MH_FILESET)
    outer_segments: list[SegmentSummary] = outer["segments"]  # type: ignore[assignment]
    outer_sections: dict[tuple[str, str], tuple[int, int, int, int]] = outer["sections"]  # type: ignore[assignment]
    fileset_entries: dict[str, tuple[int, int]] = outer["fileset_entries"]  # type: ignore[assignment]
    outer_uuid_bytes: bytes | None = outer["uuid"]  # type: ignore[assignment]
    entry_pc: int | None = outer["entry_pc"]  # type: ignore[assignment]
    x16: int | None = outer["x16"]  # type: ignore[assignment]
    fixups: tuple[int, int] | None = outer["fixups"]  # type: ignore[assignment]

    seg_by_name = {seg.name: seg for seg in outer_segments}
    has_boot_exec = "__TEXT_BOOT_EXEC" in seg_by_name
    has_data_sptm = "__DATA_SPTM" in seg_by_name
    if has_boot_exec:
        raise ValueError("Outer Mach-O contains forbidden __TEXT_BOOT_EXEC segment (kcbz != 0)")
    if has_data_sptm:
        raise ValueError("Outer Mach-O contains forbidden __DATA_SPTM segment")

    required_outer = (
        "__TEXT",
        "__PRELINK_TEXT",
        "__TEXT_EXEC",
        "__PRELINK_INFO",
        "__DATA",
        "__LINKEDIT",
    )
    for req in required_outer:
        if req not in seg_by_name:
            raise ValueError(f"Missing required outer segment {req}")

    va_base = seg_by_name["__TEXT"].vmaddr
    if (va_base % PAGE_SIZE) != 0:
        raise ValueError(f"va_base 0x{va_base:x} is not 16 KiB aligned")

    prev_end = 0
    for seg in outer_segments:
        if (seg.fileoff % PAGE_SIZE) != 0 or (seg.filesize % PAGE_SIZE) != 0:
            raise ValueError(f"Outer segment {seg.name} is not 16 KiB aligned")
        if seg.vmsize != seg.filesize:
            raise ValueError(
                f"Outer segment {seg.name} is not fully file-backed "
                f"(vmsize=0x{seg.vmsize:x} != filesize=0x{seg.filesize:x})"
            )
        if seg.vmaddr - va_base != seg.fileoff:
            raise ValueError(
                f"Outer segment {seg.name} violates fileoff == vmaddr - va_base "
                f"(fileoff=0x{seg.fileoff:x}, vmaddr-base=0x{seg.vmaddr - va_base:x})"
            )
        if seg.fileoff < prev_end:
            raise ValueError(f"Outer segment {seg.name} overlaps previous segment")
        if seg.fileoff + seg.filesize > logical_size:
            raise ValueError(f"Outer segment {seg.name} extends past EOF")
        prev_end = seg.fileoff + seg.filesize

    text_exec = seg_by_name["__TEXT_EXEC"]
    if text_exec.initprot != VM_PROT_RX or text_exec.maxprot != VM_PROT_RX:
        raise ValueError("__TEXT_EXEC must have RX permissions (0x5)")
    if ("__TEXT_EXEC", "__text") not in outer_sections:
        raise ValueError("Missing outer __TEXT_EXEC,__text section")
    te_saddr, te_ssize, te_soff, te_sflags = outer_sections[("__TEXT_EXEC", "__text")]
    if te_saddr != text_exec.vmaddr or te_soff != text_exec.fileoff or te_ssize != text_exec.vmsize:
        raise ValueError("Outer __TEXT_EXEC,__text section bounds do not match segment")
    if (te_sflags & TEXT_EXEC_SECTION_FLAGS) != TEXT_EXEC_SECTION_FLAGS:
        raise ValueError(f"Unexpected __TEXT_EXEC,__text section flags 0x{te_sflags:x}")

    if entry_pc is None or x16 is None:
        raise ValueError("Missing outer LC_UNIXTHREAD ARM64 state")
    if not (text_exec.vmaddr <= entry_pc < text_exec.vmaddr + text_exec.vmsize):
        raise ValueError(
            f"LC_UNIXTHREAD pc 0x{entry_pc:x} outside __TEXT_EXEC "
            f"[0x{text_exec.vmaddr:x}, 0x{text_exec.vmaddr + text_exec.vmsize:x})"
        )
    if x16 != text_exec.vmaddr:
        raise ValueError(f"LC_UNIXTHREAD x16 (0x{x16:x}) != __TEXT_EXEC.vmaddr (0x{text_exec.vmaddr:x})")

    if outer_uuid_bytes is None:
        raise ValueError("Missing outer LC_UUID")

    if ("__PRELINK_INFO", "__info") not in outer_sections:
        raise ValueError("Missing __PRELINK_INFO,__info section")
    _pi_addr, pi_size, pi_off, _pi_flags = outer_sections[("__PRELINK_INFO", "__info")]
    prelink_seg = seg_by_name["__PRELINK_INFO"]
    if pi_off < prelink_seg.fileoff or pi_off + pi_size > prelink_seg.fileoff + prelink_seg.filesize:
        raise ValueError("__PRELINK_INFO,__info section out of segment bounds")
    plist_raw = read_range(pi_off, pi_size).rstrip(b"\x00")
    plist_obj = plistlib.loads(plist_raw)
    if not isinstance(plist_obj, dict) or "_PrelinkInfoDictionary" not in plist_obj:
        raise ValueError("__PRELINK_INFO plist missing _PrelinkInfoDictionary")
    kcid_matches = plist_obj.get("_PrelinkKCID") == outer_uuid_bytes
    if not kcid_matches:
        raise ValueError("__PRELINK_INFO _PrelinkKCID does not match outer LC_UUID")

    if fixups is None:
        raise ValueError("Missing LC_DYLD_CHAINED_FIXUPS")
    fixups_off, fixups_sz = fixups
    linkedit_seg = seg_by_name["__LINKEDIT"]
    if (
        fixups_off < linkedit_seg.fileoff
        or fixups_off + fixups_sz > linkedit_seg.fileoff + linkedit_seg.filesize
        or fixups_sz < 32
    ):
        raise ValueError("LC_DYLD_CHAINED_FIXUPS range outside __LINKEDIT")
    fixups_data = read_range(fixups_off, fixups_sz)
    f_ver, starts_off, imports_off, symbols_off, imports_cnt, _imp_fmt, _sym_fmt = (
        struct.unpack_from("<IIIIIII", fixups_data, 0)
    )
    if f_ver != 0 or imports_cnt != 0 or starts_off >= fixups_sz or imports_off > fixups_sz or symbols_off > fixups_sz:
        raise ValueError("Invalid dyld_chained_fixups_header in __LINKEDIT")
    seg_count = struct.unpack_from("<I", fixups_data, starts_off)[0]
    if seg_count != len(outer_segments):
        raise ValueError(
            f"dyld_chained_starts_in_image seg_count ({seg_count}) != outer segment count ({len(outer_segments)})"
        )
    seg_starts = struct.unpack_from(f"<{seg_count}I", fixups_data, starts_off + 4)
    if any(s != 0 for s in seg_starts):
        raise ValueError("Expected empty chained fixups (all seg_info_offset == 0)")

    if "com.apple.kernel" not in fileset_entries:
        raise ValueError("Missing LC_FILESET_ENTRY for com.apple.kernel")
    kern_vmaddr, kern_fileoff = fileset_entries["com.apple.kernel"]
    if kern_vmaddr - va_base != kern_fileoff:
        raise ValueError("com.apple.kernel LC_FILESET_ENTRY vmaddr/fileoff mismatch")
    if kern_fileoff >= TEXT_EXEC_FILEOFF:
        raise ValueError("Unexpected com.apple.kernel fileoff outside __PRELINK_TEXT")

    inner = _parse_macho_header_from_slice(headers_region, kern_fileoff, MH_EXECUTE)
    kernel_segments: list[SegmentSummary] = inner["segments"]  # type: ignore[assignment]
    kernel_sections: dict[tuple[str, str], tuple[int, int, int, int]] = inner["sections"]  # type: ignore[assignment]
    kernel_uuid_bytes: bytes | None = inner["uuid"]  # type: ignore[assignment]
    if kernel_uuid_bytes is None:
        raise ValueError("Missing LC_UUID in inner com.apple.kernel")

    kseg_by_name = {seg.name: seg for seg in kernel_segments}
    if "__TEXT_BOOT_EXEC" in kseg_by_name:
        raise ValueError("Inner com.apple.kernel contains forbidden __TEXT_BOOT_EXEC")
    for req in ("__TEXT_EXEC", "__DATA", "__LINKEDIT"):
        if req not in kseg_by_name:
            raise ValueError(f"Inner com.apple.kernel missing segment {req}")
        outer_seg = seg_by_name[req]
        inner_seg = kseg_by_name[req]
        if (
            inner_seg.vmaddr != outer_seg.vmaddr
            or inner_seg.vmsize != outer_seg.vmsize
            or inner_seg.fileoff != outer_seg.fileoff
            or inner_seg.filesize != outer_seg.filesize
        ):
            raise ValueError(
                f"Inner com.apple.kernel segment {req} diverges from outer segment"
            )
    if ("__TEXT_EXEC", "__text") not in kernel_sections:
        raise ValueError("Inner com.apple.kernel missing __TEXT_EXEC,__text section")
    kte_addr, kte_size, kte_off, _kte_flags = kernel_sections[("__TEXT_EXEC", "__text")]
    if kte_addr != text_exec.vmaddr or kte_off != text_exec.fileoff or kte_size != text_exec.vmsize:
        raise ValueError("Inner com.apple.kernel __TEXT_EXEC,__text section diverges from outer")

    return MachOLayoutReport(
        path=path_str,
        logical_size=logical_size,
        va_base=va_base,
        entry_pc=entry_pc,
        x16=x16,
        expected_kcev=x16 - va_base,
        text_exec_vmaddr=text_exec.vmaddr,
        text_exec_fileoff=text_exec.fileoff,
        text_exec_size=text_exec.vmsize,
        has_text_boot_exec=False,
        has_data_sptm=False,
        outer_uuid=str(uuid.UUID(bytes=outer_uuid_bytes)).upper(),
        kernel_uuid=str(uuid.UUID(bytes=kernel_uuid_bytes)).upper(),
        prelink_kcid_matches=kcid_matches,
        fixups_dataoff=fixups_off,
        fixups_datasize=fixups_sz,
        outer_segments=tuple(outer_segments),
        kernel_segments=tuple(kernel_segments),
    )


_KMUTIL_PROP_RE = re.compile(r"^\s*([a-zA-Z0-9_]+)\s*:\s*(0x[0-9a-fA-F]+|\d+)\s*$")


def parse_kmutil_inspect_output(output: str) -> dict[str, int]:
    """Parse ``kmutil inspect --show-mach-boot-properties`` key/value output."""
    props: dict[str, int] = {}
    in_block = False
    for line in output.splitlines():
        stripped = line.strip()
        if stripped == "{":
            in_block = True
            continue
        if stripped == "}" and in_block:
            in_block = False
            continue
        if in_block or ":" in stripped:
            match = _KMUTIL_PROP_RE.match(line)
            if match:
                key = match.group(1)
                raw_val = match.group(2)
                props[key] = int(raw_val, 16) if raw_val.lower().startswith("0x") else int(raw_val, 10)
    if not props:
        raise ValueError("No Mach-O boot properties found in kmutil inspect output")
    return props


def run_kmutil_inspect(path: str | os.PathLike[str]) -> KmutilInspectResult:
    """Invoke Apple's ``kmutil inspect -z -B <path> --show-mach-boot-properties``."""
    kmutil_bin = shutil.which("kmutil")
    if not kmutil_bin:
        raise FileNotFoundError("kmutil not found in PATH")
    proc = subprocess.run(
        [kmutil_bin, "inspect", "-z", "-B", str(path), "--show-mach-boot-properties"],
        capture_output=True,
        text=True,
        check=False,
    )
    props: dict[str, int] = {}
    if proc.returncode == 0:
        props = parse_kmutil_inspect_output(proc.stdout)
    return KmutilInspectResult(
        returncode=proc.returncode,
        properties=props,
        stdout=proc.stdout,
        stderr=proc.stderr,
    )


# ---------------------------------------------------------------------------
# Command-Line Interface
# ---------------------------------------------------------------------------


def _parse_int_auto(value: str) -> int:
    return int(value, 0)


def _cmd_wrap(args: argparse.Namespace) -> int:
    input_path = Path(args.input)
    output_path = Path(args.output)
    raw = input_path.read_bytes()
    macho = wrap_raw_to_macho(
        raw,
        entry_offset=args.entry_offset,
        va_base=args.va_base,
    )

    if args.execute_window:
        expanded = expand_execute_window(
            macho,
            slot_bytes=args.slot_mib << 20,
            window_bytes=args.window_mib << 20,
            window_align=args.window_align_mib << 20,
        )
        write_res = write_sparse_macho(
            output_path,
            expanded.head,
            expanded.zero_hole_len,
            expanded.tail,
        )
    else:
        write_res = write_sparse_macho(output_path, macho, 0, b"")

    report = validate_macho_layout(output_path)
    kmutil_res: KmutilInspectResult | None = None
    if args.verify_kmutil:
        kmutil_res = run_kmutil_inspect(output_path)
        if kmutil_res.returncode != 0 or kmutil_res.kcbz != 0:
            print(
                f"ERROR: kmutil verification failed (rc={kmutil_res.returncode}, kcbz={kmutil_res.kcbz})",
                file=sys.stderr,
            )
            if kmutil_res.stderr:
                print(kmutil_res.stderr, file=sys.stderr)
            return 1

    if args.json:
        payload: dict[str, object] = {
            "input": str(input_path),
            "output": str(output_path),
            "execute_window": bool(args.execute_window),
            "write": asdict(write_res),
            "layout": asdict(report),
        }
        if kmutil_res is not None:
            payload["kmutil"] = {
                "returncode": kmutil_res.returncode,
                "properties": kmutil_res.properties,
                "sptm_disabled": kmutil_res.sptm_disabled,
            }
        print(json.dumps(payload, indent=2))
    else:
        print(
            f"Wrapped {input_path} ({len(raw)} bytes) -> {output_path}\n"
            f"  logical_size    : {write_res.logical_size} bytes ({write_res.logical_size / (1 << 20):.2f} MiB)\n"
            f"  allocated_bytes : {write_res.allocated_bytes} bytes ({write_res.allocated_bytes / (1 << 20):.2f} MiB)\n"
            f"  __TEXT_EXEC     : vmaddr=0x{report.text_exec_vmaddr:016x} size=0x{report.text_exec_size:x} ({report.text_exec_size / (1 << 20):.2f} MiB)\n"
            f"  entry_pc (kcep) : 0x{report.entry_pc:016x}\n"
            f"  x16 / kcev      : 0x{report.x16:016x} (kcev=0x{report.expected_kcev:x})\n"
            f"  outer_uuid      : {report.outer_uuid}\n"
            f"  __TEXT_BOOT_EXEC: ABSENT (kcbz=0, SPTM skipped)"
        )
        if kmutil_res is not None:
            print(
                f"  kmutil inspect  : OK (kcbz={kmutil_res.properties.get('kcbz')}, "
                f"kcrz={kmutil_res.properties.get('kcrz')}, kcev={kmutil_res.properties.get('kcev')})"
            )
    return 0


def _cmd_inspect(args: argparse.Namespace) -> int:
    target = Path(args.file)
    report = validate_macho_layout(target)
    kmutil_res: KmutilInspectResult | None = None
    kmutil_error: str | None = None

    if not args.no_kmutil and shutil.which("kmutil"):
        try:
            kmutil_res = run_kmutil_inspect(target)
        except Exception as exc:  # pragma: no cover - defensive
            kmutil_error = str(exc)

    failed = False
    if kmutil_res is not None:
        if kmutil_res.returncode != 0 or kmutil_res.properties.get("kcbz") != 0:
            failed = True

    if args.json:
        payload: dict[str, object] = {
            "layout": asdict(report),
            "kmutil": None
            if kmutil_res is None
            else {
                "returncode": kmutil_res.returncode,
                "properties": kmutil_res.properties,
                "sptm_disabled": kmutil_res.sptm_disabled,
                "stderr": kmutil_res.stderr,
            },
            "kmutil_error": kmutil_error,
        }
        print(json.dumps(payload, indent=2))
    else:
        print(f"Mach-O Boot Object: {target}")
        print(f"  logical_size     : {report.logical_size} bytes ({report.logical_size / (1 << 20):.2f} MiB)")
        print(f"  va_base (kclo)   : 0x{report.va_base:016x} ({report.va_base})")
        print(f"  entry_pc (kcep)  : 0x{report.entry_pc:016x} ({report.entry_pc})")
        print(f"  x16 / kcev       : 0x{report.x16:016x} (kcev=0x{report.expected_kcev:x} / {report.expected_kcev})")
        print(f"  __TEXT_EXEC      : off=0x{report.text_exec_fileoff:x} size=0x{report.text_exec_size:x}")
        print(f"  outer_uuid       : {report.outer_uuid}")
        print(f"  kernel_uuid      : {report.kernel_uuid}")
        print(f"  __TEXT_BOOT_EXEC : {'PRESENT (BAD)' if report.has_text_boot_exec else 'ABSENT (OK, kcbz=0)'}")
        print("  outer_segments   :")
        for seg in report.outer_segments:
            print(
                f"    {seg.name:<16s} vm=0x{seg.vmaddr:016x} off=0x{seg.fileoff:08x} "
                f"sz=0x{seg.filesize:08x} prot=0x{seg.initprot:x} nsects={seg.nsects}"
            )
        if kmutil_res is not None:
            print(f"  kmutil_rc        : {kmutil_res.returncode}")
            if kmutil_res.properties:
                for k, v in kmutil_res.properties.items():
                    print(f"    kmutil.{k:<4s} = {v} (0x{v:x})")
            if kmutil_res.returncode != 0 and kmutil_res.stderr:
                print(f"  kmutil_stderr    : {kmutil_res.stderr.strip()}", file=sys.stderr)
        elif kmutil_error:
            print(f"  kmutil_error     : {kmutil_error}", file=sys.stderr)

    return 1 if failed else 0


def _cmd_check_chip(args: argparse.Namespace) -> int:
    chip_id = parse_chip_id(args.chip_id_hex)
    needs_window = uses_execute_window(chip_id)
    chip_name = KNOWN_CHIP_NAMES.get(chip_id, f"Apple Silicon (0x{chip_id:04X})")
    if args.json:
        print(
            json.dumps(
                {
                    "chip_id": chip_id,
                    "chip_id_hex": f"0x{chip_id:04X}",
                    "chip_name": chip_name,
                    "uses_execute_window": needs_window,
                    "boot_format": "macho_fileset_ctxr" if needs_window else "raw_kmutil",
                },
                indent=2,
            )
        )
    else:
        mode = "MH_FILESET Mach-O + CTXR execute window (kmutil --compress)" if needs_window else "raw (kmutil --raw)"
        print(
            f"chip_id=0x{chip_id:04X} name=\"{chip_name}\" "
            f"uses_execute_window={'true' if needs_window else 'false'} boot_mode=\"{mode}\""
        )
    return 0


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="m4_macho_boot.py",
        description="Clean-room MIT Apple M4/M5/M6 MH_FILESET CTXR execute-window Mach-O boot object tool.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_wrap = sub.add_parser(
        "wrap",
        help="Wrap raw Stage 1 binary into MH_FILESET Mach-O (optionally sparse-padded for CTXR execute window).",
    )
    p_wrap.add_argument("input", help="Input raw Stage 1 binary (e.g. m1n1-m4-stage1.bin)")
    p_wrap.add_argument("output", help="Output Mach-O path")
    p_wrap.add_argument(
        "--execute-window",
        action="store_true",
        help="Expand __TEXT_EXEC as a sparse file to cover slot + alignment + CTXR execute window",
    )
    p_wrap.add_argument(
        "--slot-mib",
        type=int,
        default=DEFAULT_SLOT_BYTES >> 20,
        help="Stage 1 slot reservation in MiB (default: 16)",
    )
    p_wrap.add_argument(
        "--window-mib",
        type=int,
        default=DEFAULT_WINDOW_BYTES >> 20,
        help="CTXR execute window size in MiB (default: 128)",
    )
    p_wrap.add_argument(
        "--window-align-mib",
        type=int,
        default=DEFAULT_WINDOW_ALIGN >> 20,
        help="Execute window alignment in MiB (default: 2)",
    )
    p_wrap.add_argument(
        "--entry-offset",
        type=_parse_int_auto,
        default=DEFAULT_ENTRY_OFFSET,
        help="Raw entry point offset in bytes (default: 0x800)",
    )
    p_wrap.add_argument(
        "--va-base",
        type=_parse_int_auto,
        default=DEFAULT_VA_BASE,
        help=f"Base virtual address (default: 0x{DEFAULT_VA_BASE:016x})",
    )
    p_wrap.add_argument(
        "--verify-kmutil",
        action="store_true",
        help="Run kmutil inspect --show-mach-boot-properties after writing and assert kcbz == 0",
    )
    p_wrap.add_argument("--json", action="store_true", help="Emit JSON output")
    p_wrap.set_defaults(func=_cmd_wrap)

    p_inspect = sub.add_parser(
        "inspect",
        help="Validate Mach-O boot object layout and run kmutil inspect --show-mach-boot-properties.",
    )
    p_inspect.add_argument("file", help="Path to Mach-O boot object")
    p_inspect.add_argument(
        "--no-kmutil",
        action="store_true",
        help="Skip invoking Apple's kmutil binary (structural validation only)",
    )
    p_inspect.add_argument("--json", action="store_true", help="Emit JSON output")
    p_inspect.set_defaults(func=_cmd_inspect)

    p_chip = sub.add_parser(
        "check-chip",
        help="Check whether an Apple Silicon chip ID requires the CTXR execute-window Mach-O wrapper.",
    )
    p_chip.add_argument("chip_id_hex", help="Chip ID in hex (e.g. 0x8132, t8132, 6041)")
    p_chip.add_argument("--json", action="store_true", help="Emit JSON output")
    p_chip.set_defaults(func=_cmd_check_chip)

    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())

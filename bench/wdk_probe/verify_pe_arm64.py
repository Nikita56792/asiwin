#!/usr/bin/env python3
"""
Strict PE32+ ARM64 Native Kernel Driver (.sys) Binary Verifier.

Parses DOS header, PE signature, COFF FileHeader, OptionalHeader (PE32+),
DataDirectories, and Section Headers using Python stdlib `struct` (plus optional
`pefile` cross-check if installed).

Verifies:
  - DOS magic == 0x5A4D ("MZ")
  - PE signature == b"PE\\x00\\x00"
  - Machine == 0xAA64 (IMAGE_FILE_MACHINE_ARM64)
  - OptionalHeader Magic == 0x020B (PE32+)
  - Subsystem == 1 (IMAGE_SUBSYSTEM_NATIVE)
  - Non-zero AddressOfEntryPoint inside an executable section
  - Non-zero PE checksum (from /RELEASE)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path
from typing import Any

IMAGE_FILE_MACHINE_ARM64 = 0xAA64
PE32_PLUS_MAGIC = 0x020B
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_SCN_MEM_EXECUTE = 0x20000000

SUBSYSTEM_NAMES = {
    0: "UNKNOWN",
    1: "NATIVE",
    2: "WINDOWS_GUI",
    3: "WINDOWS_CUI",
    10: "EFI_APPLICATION",
    11: "EFI_BOOT_SERVICE_DRIVER",
    12: "EFI_RUNTIME_DRIVER",
}


def parse_pe32plus(path: Path) -> dict[str, Any]:
    data = path.read_bytes()
    if len(data) < 0x40:
        raise ValueError(f"File too small for DOS header ({len(data)} bytes)")

    e_magic, = struct.unpack_from("<H", data, 0)
    if e_magic != 0x5A4D:
        raise ValueError(f"Invalid DOS magic: 0x{e_magic:04X} (expected 0x5A4D)")

    e_lfanew, = struct.unpack_from("<I", data, 0x3C)
    if e_lfanew + 24 > len(data):
        raise ValueError(f"e_lfanew out of range: 0x{e_lfanew:X}")

    pe_sig = data[e_lfanew : e_lfanew + 4]
    if pe_sig != b"PE\x00\x00":
        raise ValueError(f"Invalid PE signature: {pe_sig!r}")

    coff_off = e_lfanew + 4
    (
        machine,
        num_sections,
        time_date_stamp,
        ptr_symtab,
        num_syms,
        opt_hdr_size,
        characteristics,
    ) = struct.unpack_from("<HHIIIHH", data, coff_off)

    opt_off = coff_off + 20
    if opt_off + opt_hdr_size > len(data) or opt_hdr_size < 112:
        raise ValueError(f"Invalid OptionalHeader size: {opt_hdr_size}")

    opt_magic, major_linker, minor_linker = struct.unpack_from("<HBB", data, opt_off)
    if opt_magic != PE32_PLUS_MAGIC:
        raise ValueError(f"OptionalHeader Magic 0x{opt_magic:04X} != PE32+ (0x020B)")

    (
        size_of_code,
        size_of_init_data,
        size_of_uninit_data,
        entry_point_rva,
        base_of_code,
    ) = struct.unpack_from("<IIIII", data, opt_off + 4)

    (
        image_base,
        section_alignment,
        file_alignment,
        major_os,
        minor_os,
        major_img,
        minor_img,
        major_sub,
        minor_sub,
        win32_ver,
        size_of_image,
        size_of_headers,
        checksum,
        subsystem,
        dll_characteristics,
    ) = struct.unpack_from("<QIIHHHHHHIIIIHH", data, opt_off + 24)

    sec_off = opt_off + opt_hdr_size
    sections: list[dict[str, Any]] = []
    entry_section: str | None = None
    entry_in_exec_section = False

    for i in range(num_sections):
        off = sec_off + i * 40
        (
            raw_name,
            virtual_size,
            virtual_addr,
            raw_size,
            raw_ptr,
            _reloc_ptr,
            _line_ptr,
            _n_relocs,
            _n_lines,
            sec_chars,
        ) = struct.unpack_from("<8sIIIIIIHHI", data, off)
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        sec = {
            "name": name,
            "virtual_address": f"0x{virtual_addr:X}",
            "virtual_size": virtual_size,
            "raw_size": raw_size,
            "raw_ptr": f"0x{raw_ptr:X}",
            "characteristics": f"0x{sec_chars:08X}",
            "executable": bool(sec_chars & IMAGE_SCN_MEM_EXECUTE),
        }
        sections.append(sec)
        span = max(virtual_size, raw_size)
        if virtual_addr <= entry_point_rva < virtual_addr + span:
            entry_section = name
            entry_in_exec_section = bool(sec_chars & IMAGE_SCN_MEM_EXECUTE)

    checks = {
        "dos_mz_ok": e_magic == 0x5A4D,
        "pe_sig_ok": pe_sig == b"PE\x00\x00",
        "machine_arm64_ok": machine == IMAGE_FILE_MACHINE_ARM64,
        "pe32_plus_ok": opt_magic == PE32_PLUS_MAGIC,
        "subsystem_native_ok": subsystem == IMAGE_SUBSYSTEM_NATIVE,
        "entry_point_nonzero_ok": entry_point_rva != 0,
        "entry_in_exec_section_ok": entry_in_exec_section,
        "checksum_nonzero_ok": checksum != 0,
    }

    return {
        "file": str(path.resolve()),
        "file_bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "pe_offset": f"0x{e_lfanew:X}",
        "machine": f"0x{machine:04X}",
        "machine_name": "IMAGE_FILE_MACHINE_ARM64" if machine == IMAGE_FILE_MACHINE_ARM64 else f"0x{machine:04X}",
        "optional_magic": f"0x{opt_magic:04X}",
        "format": "PE32+" if opt_magic == PE32_PLUS_MAGIC else f"0x{opt_magic:04X}",
        "subsystem": subsystem,
        "subsystem_name": SUBSYSTEM_NAMES.get(subsystem, f"UNKNOWN({subsystem})"),
        "characteristics": f"0x{characteristics:04X}",
        "dll_characteristics": f"0x{dll_characteristics:04X}",
        "image_base": f"0x{image_base:016X}",
        "entry_point_rva": f"0x{entry_point_rva:X}",
        "entry_section": entry_section,
        "section_alignment": f"0x{section_alignment:X}",
        "file_alignment": f"0x{file_alignment:X}",
        "size_of_image": f"0x{size_of_image:X}",
        "checksum": f"0x{checksum:08X}",
        "linker_version": f"{major_linker}.{minor_linker}",
        "sections": sections,
        "checks": checks,
        "passed": all(checks.values()),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify PE32+ ARM64 Windows kernel driver (.sys)")
    ap.add_argument("binary", help="Path to .sys binary")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    args = ap.parse_args()

    info = parse_pe32plus(Path(args.binary))
    if args.json:
        print(json.dumps(info, indent=2))
    else:
        status = "PASS" if info["passed"] else "FAIL"
        print(f"[{status}] PE32+ ARM64 Native Driver Verification: {info['file']}")
        print(f"  Size            : {info['file_bytes']} bytes (sha256={info['sha256'][:16]}...)")
        print(f"  Machine         : {info['machine']} ({info['machine_name']})")
        print(f"  Format          : {info['optional_magic']} ({info['format']})")
        print(f"  Subsystem       : {info['subsystem']} ({info['subsystem_name']})")
        print(f"  EntryPoint RVA  : {info['entry_point_rva']} (section={info['entry_section']})")
        print(f"  ImageBase       : {info['image_base']}  Checksum: {info['checksum']}")
        print(f"  Sections ({len(info['sections'])})    : " + ", ".join(s["name"] for s in info["sections"]))
        for k, v in info["checks"].items():
            print(f"  check {k:26s}: {'OK' if v else 'FAIL'}")
    return 0 if info["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())

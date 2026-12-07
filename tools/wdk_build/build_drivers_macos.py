#!/usr/bin/env python3
"""
Tier A — Instant Native macOS PE32+ ARM64 Kernel Driver Core Cross-Builder.

Discovers every driver under `/Users/nikitasyzdykov/Desktop/w11/drivers/`
(`core/*.c` and optional `render3d/*.c`), cross-compiles each portable C11 core
with Homebrew LLVM `clang --target=aarch64-pc-windows-msvc -ffreestanding -std=c11
-O2 -Wall -Wextra -Werror`, links each with a minimal freestanding Windows ARM64
`DriverEntry` shim using `lld-link /MACHINE:ARM64 /SUBSYSTEM:NATIVE /DRIVER
/ENTRY:DriverEntry /NODEFAULTLIB`, verifies every produced PE32+ `.sys` header
(including mathematical PE32+ checksum verification), and emits `manifest.json`
under `/Volumes/w11-dev/drivers-build/macos-pe32/`.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any

W11_ROOT = Path(os.environ.get("W11_ROOT", "/Users/nikitasyzdykov/Desktop/w11"))
W11_DEV = Path(os.environ.get("W11_DEV", "/Volumes/w11-dev"))
DRIVERS_ROOT = W11_ROOT / "drivers"
SCRIPT_DIR = Path(__file__).resolve().parent
SHIM_SRC = SCRIPT_DIR / "driver_entry_shim.c"
DEFAULT_OUT_DIR = W11_DEV / "drivers-build" / "macos-pe32"

IMAGE_FILE_MACHINE_ARM64 = 0xAA64
PE32_PLUS_MAGIC = 0x020B
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_SCN_CNT_CODE = 0x00000020
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100

SUBSYSTEM_NAMES = {
    0: "UNKNOWN",
    1: "NATIVE",
    2: "WINDOWS_GUI",
    3: "WINDOWS_CUI",
    10: "EFI_APPLICATION",
    11: "EFI_BOOT_SERVICE_DRIVER",
    12: "EFI_RUNTIME_DRIVER",
}


def build_env() -> dict[str, str]:
    env = os.environ.copy()
    prefix = "/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/opt/homebrew/sbin"
    env["PATH"] = f"{prefix}:{env.get('PATH', '')}"
    return env


def resolve_tool(name: str, env: dict[str, str], required: bool = True) -> str | None:
    found = shutil.which(name, path=env["PATH"])
    if not found and required:
        raise RuntimeError(f"Required toolchain binary not found on PATH: {name}")
    return found


def tool_version(binary: str, env: dict[str, str]) -> str:
    try:
        proc = subprocess.run(
            [binary, "--version"],
            env=env,
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        first = (proc.stdout or proc.stderr).strip().splitlines()
        return first[0] if first else "unknown"
    except Exception:
        return "unknown"


def infer_target_name(driver_dir: Path) -> str:
    """Read <TargetName> or <RootNamespace> from win/*.vcxproj, else CamelCase."""
    win_dir = driver_dir / "win"
    if win_dir.is_dir():
        for vcxproj in sorted(win_dir.glob("*.vcxproj")):
            try:
                tree = ET.parse(vcxproj)
                root = tree.getroot()
                for tag in ("TargetName", "RootNamespace"):
                    for elem in root.iter():
                        if elem.tag.endswith(f"}}{tag}") or elem.tag == tag:
                            text = (elem.text or "").strip()
                            if text and "$(" not in text:
                                return text
            except ET.ParseError:
                pass
    parts = re.split(r"[-_]+", driver_dir.name)
    return "".join(p.capitalize() for p in parts if p)


def discover_driver_sources(driver_dir: Path) -> tuple[list[Path], list[Path]]:
    """Return (source_c_files, include_dirs) for a driver directory."""
    sources: list[Path] = []
    include_dirs: list[Path] = []

    for sub in ("core", "render3d"):
        sub_path = driver_dir / sub
        if sub_path.is_dir():
            include_dirs.append(sub_path)
            for c_file in sorted(sub_path.rglob("*.c")):
                if c_file.name.startswith("test_") or c_file.name.endswith("_test.c"):
                    continue
                sources.append(c_file)

    inc_dir = driver_dir / "include"
    if inc_dir.is_dir():
        include_dirs.append(inc_dir)
    include_dirs.append(driver_dir)

    return sources, include_dirs


def compute_pe_checksum(data: bytes, checksum_offset: int) -> int:
    """Compute standard Microsoft PE32+ image checksum (matches MapFileAndCheckSum / lld-link /RELEASE)."""
    acc = 0
    length = len(data)
    for off in range(0, length, 2):
        if off == checksum_offset or off == checksum_offset + 2:
            continue
        if off + 1 < length:
            word = data[off] | (data[off + 1] << 8)
        else:
            word = data[off]
        acc += word
        acc = (acc & 0xFFFF) + (acc >> 16)
    acc = (acc & 0xFFFF) + (acc >> 16)
    return (acc + length) & 0xFFFFFFFF


def verify_pe32plus_arm64(
    sys_path: Path,
    llvm_readobj: str | None,
    env: dict[str, str],
) -> dict[str, Any]:
    """Strictly parse and verify a PE32+ ARM64 IMAGE_SUBSYSTEM_NATIVE `.sys` binary."""
    data = sys_path.read_bytes()
    if len(data) < 0x40:
        raise ValueError(f"{sys_path.name}: file too small for DOS header ({len(data)} bytes)")

    (e_magic,) = struct.unpack_from("<H", data, 0)
    if e_magic != 0x5A4D:
        raise ValueError(f"{sys_path.name}: invalid DOS magic 0x{e_magic:04X} (expected 0x5A4D)")

    (e_lfanew,) = struct.unpack_from("<I", data, 0x3C)
    if e_lfanew + 24 > len(data):
        raise ValueError(f"{sys_path.name}: e_lfanew 0x{e_lfanew:X} out of range")

    if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise ValueError(f"{sys_path.name}: missing PE\\0\\0 signature at 0x{e_lfanew:X}")

    coff_off = e_lfanew + 4
    (
        machine,
        num_sections,
        time_date_stamp,
        _ptr_symtab,
        _num_syms,
        opt_hdr_size,
        characteristics,
    ) = struct.unpack_from("<HHIIIHH", data, coff_off)

    opt_off = coff_off + 20
    if opt_off + opt_hdr_size > len(data) or opt_hdr_size < 112:
        raise ValueError(f"{sys_path.name}: invalid OptionalHeader size {opt_hdr_size}")

    opt_magic, major_linker, minor_linker = struct.unpack_from("<HBB", data, opt_off)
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
        _win32_ver,
        size_of_image,
        size_of_headers,
        header_checksum,
        subsystem,
        dll_characteristics,
    ) = struct.unpack_from("<QIIHHHHHHIIIIHH", data, opt_off + 24)

    checksum_off = opt_off + 64
    computed_checksum = compute_pe_checksum(data, checksum_off)

    sec_off = opt_off + opt_hdr_size
    sections: list[dict[str, Any]] = []
    entry_section: str | None = None
    text_section: dict[str, Any] | None = None

    for idx in range(num_sections):
        off = sec_off + idx * 40
        if off + 40 > len(data):
            raise ValueError(f"{sys_path.name}: truncated section table at index {idx}")
        raw_name, v_size, v_addr, raw_size, raw_ptr, _, _, _, _, sec_chars = struct.unpack_from(
            "<8sIIIIIIHHI", data, off
        )
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        is_exec = bool(sec_chars & IMAGE_SCN_MEM_EXECUTE)
        is_code = bool(sec_chars & IMAGE_SCN_CNT_CODE)
        sec_info = {
            "name": name,
            "virtual_address": f"0x{v_addr:08X}",
            "virtual_size": v_size,
            "raw_size": raw_size,
            "raw_pointer": f"0x{raw_ptr:08X}",
            "characteristics": f"0x{sec_chars:08X}",
            "executable": is_exec,
            "contains_code": is_code,
        }
        sections.append(sec_info)
        if name == ".text":
            text_section = sec_info
        span = max(v_size, raw_size)
        if v_addr <= entry_point_rva < v_addr + span:
            entry_section = name

    checks: dict[str, bool] = {
        "dos_mz_magic": True,
        "pe_signature": True,
        "machine_arm64_0xAA64": machine == IMAGE_FILE_MACHINE_ARM64,
        "optional_header_pe32_plus_0x020B": opt_magic == PE32_PLUS_MAGIC,
        "subsystem_native_1": subsystem == IMAGE_SUBSYSTEM_NATIVE,
        "checksum_nonzero": header_checksum != 0,
        "checksum_valid": header_checksum == computed_checksum,
        "entrypoint_nonzero": entry_point_rva != 0,
        "entrypoint_in_text": entry_section == ".text",
        "text_section_executable_nonempty": (
            text_section is not None
            and text_section["executable"]
            and text_section["contains_code"]
            and text_section["virtual_size"] > 0
            and text_section["raw_size"] > 0
        ),
        "dll_dynamic_base": bool(dll_characteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE),
        "dll_nx_compat": bool(dll_characteristics & IMAGE_DLLCHARACTERISTICS_NX_COMPAT),
    }

    if llvm_readobj:
        proc = subprocess.run(
            [llvm_readobj, "--file-headers", str(sys_path)],
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        checks["llvm_readobj_arm64_native"] = (
            proc.returncode == 0
            and "IMAGE_FILE_MACHINE_ARM64" in proc.stdout
            and "IMAGE_SUBSYSTEM_NATIVE" in proc.stdout
        )

    failed = [k for k, v in checks.items() if not v]
    if failed:
        raise ValueError(f"{sys_path.name}: PE32+ verification failed checks: {', '.join(failed)}")

    sha256 = hashlib.sha256(data).hexdigest()
    return {
        "verified": True,
        "size_bytes": len(data),
        "sha256": sha256,
        "machine": f"0x{machine:04X}",
        "pe_format": "PE32+",
        "opt_magic": f"0x{opt_magic:04X}",
        "subsystem": SUBSYSTEM_NAMES.get(subsystem, str(subsystem)),
        "subsystem_id": subsystem,
        "linker_version": f"{major_linker}.{minor_linker}",
        "image_base": f"0x{image_base:016X}",
        "size_of_image": size_of_image,
        "size_of_code": size_of_code,
        "entry_point_rva": f"0x{entry_point_rva:08X}",
        "entry_section": entry_section,
        "header_checksum": f"0x{header_checksum:08X}",
        "computed_checksum": f"0x{computed_checksum:08X}",
        "characteristics": f"0x{characteristics:04X}",
        "dll_characteristics": f"0x{dll_characteristics:04X}",
        "timestamp": time_date_stamp,
        "sections": sections,
        "checks": checks,
    }


def list_defined_code_symbols(obj_paths: list[Path], llvm_nm: str | None, env: dict[str, str]) -> list[str]:
    if not llvm_nm:
        return []
    syms: list[str] = []
    for obj in obj_paths:
        proc = subprocess.run(
            [llvm_nm, "--defined-only", "--extern-only", str(obj)],
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        if proc.returncode == 0:
            for line in proc.stdout.splitlines():
                parts = line.strip().split()
                if len(parts) >= 3 and parts[1] in ("T", "t"):
                    syms.append(parts[2])
    return sorted(set(syms))


def build_driver(
    driver_dir: Path,
    out_dir: Path,
    clang: str,
    lld_link: str,
    llvm_readobj: str | None,
    llvm_nm: str | None,
    env: dict[str, str],
) -> dict[str, Any]:
    t0 = time.monotonic()
    sources, include_dirs = discover_driver_sources(driver_dir)
    target_name = infer_target_name(driver_dir)

    if not sources:
        return {
            "driver": driver_dir.name,
            "target_name": target_name,
            "status": "skipped",
            "reason": "no core/*.c or render3d/*.c sources found",
        }

    obj_dir = out_dir / "obj" / driver_dir.name
    obj_dir.mkdir(parents=True, exist_ok=True)

    common_cflags = [
        "--target=aarch64-pc-windows-msvc",
        "-ffreestanding",
        "-fno-stack-protector",
        "-mno-stack-arg-probe",
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
    ]
    inc_flags = [f"-I{inc}" for inc in include_dirs]

    core_objs: list[Path] = []
    for src in sources:
        rel_tag = src.relative_to(driver_dir).as_posix().replace("/", "_")
        obj_path = obj_dir / f"{Path(rel_tag).stem}.obj"
        cmd = [clang, *common_cflags, *inc_flags, "-c", str(src), "-o", str(obj_path)]
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60, check=False)
        if proc.returncode != 0:
            raise RuntimeError(
                f"Compile failed for {src.relative_to(W11_ROOT)}:\n"
                f"CMD: {' '.join(cmd)}\n{proc.stdout}\n{proc.stderr}"
            )
        core_objs.append(obj_path)

    shim_obj = obj_dir / "driver_entry_shim.obj"
    shim_cmd = [
        clang,
        *common_cflags,
        "-fno-builtin",
        f'-DASI_DRIVER_NAME="{target_name}"',
        "-c",
        str(SHIM_SRC),
        "-o",
        str(shim_obj),
    ]
    proc = subprocess.run(shim_cmd, env=env, capture_output=True, text=True, timeout=60, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"Shim compile failed for {driver_dir.name}:\n{proc.stdout}\n{proc.stderr}")

    sys_path = out_dir / f"{target_name}.sys"
    link_cmd = [
        lld_link,
        "/MACHINE:ARM64",
        "/SUBSYSTEM:NATIVE",
        "/DRIVER",
        "/ENTRY:DriverEntry",
        "/NODEFAULTLIB",
        "/DYNAMICBASE",
        "/NXCOMPAT",
        "/OPT:NOREF",
        "/OPT:NOICF",
        "/RELEASE",
        f"/OUT:{sys_path}",
        *[str(o) for o in core_objs],
        str(shim_obj),
    ]
    proc = subprocess.run(link_cmd, env=env, capture_output=True, text=True, timeout=60, check=False)
    if proc.returncode != 0:
        raise RuntimeError(
            f"lld-link failed for {target_name}.sys:\nCMD: {' '.join(link_cmd)}\n{proc.stdout}\n{proc.stderr}"
        )

    pe_info = verify_pe32plus_arm64(sys_path, llvm_readobj, env)
    core_symbols = list_defined_code_symbols(core_objs, llvm_nm, env)

    return {
        "driver": driver_dir.name,
        "target_name": target_name,
        "status": "passed",
        "sys_path": str(sys_path),
        "sources": [str(s.relative_to(W11_ROOT)) for s in sources],
        "source_count": len(sources),
        "has_render3d": any("render3d" in s.parts for s in sources),
        "core_text_symbols_count": len(core_symbols),
        "core_text_symbols": core_symbols,
        "build_seconds": round(time.monotonic() - t0, 3),
        "pe32_plus": pe_info,
    }


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Tier A: Native macOS PE32+ ARM64 driver core cross-builder."
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=DEFAULT_OUT_DIR,
        help=f"Output directory for `.sys` binaries and manifest.json (default: {DEFAULT_OUT_DIR})",
    )
    parser.add_argument(
        "--driver",
        action="append",
        help="Optional driver directory name filter (repeatable, e.g. --driver apple-agx)",
    )
    parser.add_argument(
        "--clean",
        action="store_true",
        help="Remove existing build output directory before building",
    )
    args = parser.parse_args()

    if not SHIM_SRC.is_file():
        print(f"[ERROR] Missing freestanding DriverEntry shim: {SHIM_SRC}", file=sys.stderr)
        return 1
    if not DRIVERS_ROOT.is_dir():
        print(f"[ERROR] Drivers directory not found: {DRIVERS_ROOT}", file=sys.stderr)
        return 1

    env = build_env()
    clang = resolve_tool("clang", env, required=True)
    lld_link = resolve_tool("lld-link", env, required=True)
    llvm_readobj = resolve_tool("llvm-readobj", env, required=False)
    llvm_nm = resolve_tool("llvm-nm", env, required=False)
    assert clang and lld_link

    out_dir: Path = args.out_dir
    if args.clean and out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    driver_dirs = sorted(p for p in DRIVERS_ROOT.iterdir() if p.is_dir() and not p.name.startswith("."))
    if args.driver:
        wanted = set(args.driver)
        driver_dirs = [d for d in driver_dirs if d.name in wanted]
        missing = wanted - {d.name for d in driver_dirs}
        if missing:
            print(f"[ERROR] Unknown driver(s): {', '.join(sorted(missing))}", file=sys.stderr)
            return 1

    results: list[dict[str, Any]] = []
    failures: list[str] = []

    print(f"=== Tier A: Native macOS PE32+ ARM64 Driver Cross-Build ===")
    print(f"Toolchain : {clang} | {lld_link}")
    print(f"Output    : {out_dir}")
    print(f"Drivers   : {[d.name for d in driver_dirs]}")
    print()

    for d in driver_dirs:
        try:
            res = build_driver(d, out_dir, clang, lld_link, llvm_readobj, llvm_nm, env)
            results.append(res)
            if res["status"] == "passed":
                pe = res["pe32_plus"]
                print(
                    f"[PASS] {res['target_name']}.sys "
                    f"({res['source_count']} C11 srcs, {res['core_text_symbols_count']} core fns, "
                    f"{pe['size_bytes']} B, {pe['machine']} {pe['pe_format']} {pe['subsystem']}, "
                    f"chk={pe['header_checksum']}, ep={pe['entry_point_rva']} in {pe['entry_section']})"
                )
            else:
                print(f"[SKIP] {d.name}: {res['reason']}")
        except Exception as exc:
            failures.append(f"{d.name}: {exc}")
            results.append({"driver": d.name, "status": "failed", "error": str(exc)})
            print(f"[FAIL] {d.name}: {exc}", file=sys.stderr)

    built = [r for r in results if r["status"] == "passed"]
    manifest = {
        "schema_version": 1,
        "tier": "A-macos-pe32-arm64",
        "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "host_platform": f"{os.uname().sysname}-{os.uname().machine}",
        "toolchain": {
            "clang": clang,
            "clang_version": tool_version(clang, env),
            "lld_link": lld_link,
            "lld_link_version": tool_version(lld_link, env),
            "llvm_readobj": llvm_readobj,
        },
        "target_triple": "aarch64-pc-windows-msvc",
        "output_dir": str(out_dir),
        "summary": {
            "discovered_drivers": len(driver_dirs),
            "built_and_verified": len(built),
            "skipped": sum(1 for r in results if r["status"] == "skipped"),
            "failed": len(failures),
            "all_passed": len(failures) == 0 and len(built) > 0,
        },
        "drivers": results,
    }

    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print()
    print(f"Manifest written: {manifest_path}")
    print(
        f"Summary: {manifest['summary']['built_and_verified']}/{manifest['summary']['discovered_drivers']} "
        f"built & verified, {manifest['summary']['failed']} failed."
    )

    return 0 if manifest["summary"]["all_passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

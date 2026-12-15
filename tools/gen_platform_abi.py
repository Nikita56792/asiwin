#!/usr/bin/env python3
"""
Single-Source-of-Truth Platform ABI Code Generator & Drift Checker for AsiWin.

Zero external dependencies (Python 3 stdlib only).
Reads specs/platform_abi.json and generates 4 strictly synchronized ABI artifacts:
  1. firmware/AsiWinPkg/Include/AsiWinPlatformAbiGen.h     (UEFI / EDK2 UINT64/ULL)
  2. drivers/common/asiwin_platform_abi_gen.h              (WDK / Kernel C11)
  3. hypervisor/el2_security/include/hv_win_abi_gen.h      (Freestanding C11 / m1n1)
  4. hypervisor/asiwin_platform_abi_gen.py                 (Python 3 constants)

Usage:
    python3 tools/gen_platform_abi.py --generate
    python3 tools/gen_platform_abi.py --check
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import uuid
from pathlib import Path
from typing import Any

W11_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SPEC_PATH = W11_ROOT / "specs" / "platform_abi.json"

TARGET_UEFI_H = "firmware/AsiWinPkg/Include/AsiWinPlatformAbiGen.h"
TARGET_WDK_H = "drivers/common/asiwin_platform_abi_gen.h"
TARGET_EL2_H = "hypervisor/el2_security/include/hv_win_abi_gen.h"
TARGET_PY = "hypervisor/asiwin_platform_abi_gen.py"

ALL_TARGETS = (
    TARGET_UEFI_H,
    TARGET_WDK_H,
    TARGET_EL2_H,
    TARGET_PY,
)

C_HEADER_TARGETS = (
    TARGET_UEFI_H,
    TARGET_WDK_H,
    TARGET_EL2_H,
)

_RE_FORBIDDEN_FPU = re.compile(r"\b(float|double)\b")
_RE_FORBIDDEN_CALLS = re.compile(
    r"\b(gets|strcpy|strcat|sprintf|vsprintf|malloc|calloc|realloc)\s*\("
)
_RE_FORBIDDEN_HEAP_WORD = re.compile(r"\b(malloc|calloc|realloc)\b")


def _parse_int(val: Any) -> int:
    if isinstance(val, int) and not isinstance(val, bool):
        return val
    if isinstance(val, str):
        return int(val, 0)
    raise ValueError(f"Expected int or hex string, got {val!r}")


def _fmt_hex64_c(val: int) -> str:
    return f"0x{val:016X}ULL"


def _fmt_hex32_c(val: int, *, u64: bool = False) -> str:
    suf = "ULL" if u64 else "U"
    return f"0x{val:08X}{suf}"


def _fmt_guid_c_init(guid_str: str) -> str:
    u = uuid.UUID(guid_str)
    d1, d2, d3, d4_hi, d4_lo, node = u.fields
    tail = [
        d4_hi,
        d4_lo,
        (node >> 40) & 0xFF,
        (node >> 32) & 0xFF,
        (node >> 24) & 0xFF,
        (node >> 16) & 0xFF,
        (node >> 8) & 0xFF,
        node & 0xFF,
    ]
    tail_str = ", ".join(f"0x{b:02X}U" for b in tail)
    return f"{{ 0x{d1:08X}U, 0x{d2:04X}U, 0x{d3:04X}U, {{ {tail_str} }} }}"


def load_platform_abi(spec_path: Path = DEFAULT_SPEC_PATH) -> dict[str, Any]:
    return json.loads(spec_path.read_text(encoding="utf-8"))


def validate_platform_abi(spec: dict[str, Any]) -> list[str]:
    """Validate internal mathematical & security invariants of specs/platform_abi.json."""
    errors: list[str] = []

    if spec.get("schema_version") != 1:
        errors.append(f"Unsupported schema_version: {spec.get('schema_version')!r} (expected 1)")

    for key in (
        "hvc_registry",
        "hv_win_flags",
        "boot_profiles",
        "asiboot0_manifest",
        "el2_vault",
        "fixed_mmio_and_spi",
    ):
        if key not in spec:
            errors.append(f"Missing required top-level key: {key}")
    if errors:
        return errors

    # 1. HVC registry uniqueness and 0xC6000039 / 0xC6000040 collision guard
    seen_ids: dict[int, str] = {}
    seen_macros: dict[str, int] = {}
    for entry in spec["hvc_registry"]:
        hvc_id = _parse_int(entry["id"])
        name = entry["name"]
        aliases = entry.get("aliases", [])
        if hvc_id in seen_ids:
            errors.append(f"Duplicate HVC ID 0x{hvc_id:08X}: {seen_ids[hvc_id]} vs {name}")
        seen_ids[hvc_id] = name
        for sym in [name, *aliases]:
            if sym in seen_macros:
                errors.append(
                    f"Duplicate HVC macro {sym}: 0x{seen_macros[sym]:08X} vs 0x{hvc_id:08X}"
                )
            seen_macros[sym] = hvc_id

    cam_ctrl = next((e for e in spec["hvc_registry"] if _parse_int(e["id"]) == 0xC6000039), None)
    if cam_ctrl is None or cam_ctrl["name"] != "HV_WIN_HVC_CAM_CTRL" or cam_ctrl["subsystem"] != "camera_isp":
        errors.append("0xC6000039 must be exclusively HV_WIN_HVC_CAM_CTRL (subsystem camera_isp)")
    elif "ASI_NVVARS_RUNTIME_HVC_ID" in cam_ctrl.get("aliases", []):
        errors.append("0xC6000039 MUST NOT list ASI_NVVARS_RUNTIME_HVC_ID as an alias")

    nvram = next((e for e in spec["hvc_registry"] if _parse_int(e["id"]) == 0xC6000040), None)
    if nvram is None or nvram["name"] != "HV_WIN_HVC_NVRAM" or "ASI_NVVARS_RUNTIME_HVC_ID" not in nvram.get("aliases", []):
        errors.append("0xC6000040 must be HV_WIN_HVC_NVRAM with alias ASI_NVVARS_RUNTIME_HVC_ID")

    # 2. HV_WIN_FLAG_* bit uniqueness and Wave 11 / Wave 12-13 separation
    flags_cfg = spec["hv_win_flags"]
    bits_by_num: dict[int, str] = {}
    bits_by_name: dict[str, int] = {}
    for entry in flags_cfg["bits"]:
        bit = int(entry["bit"])
        name = entry["name"]
        wave = entry["wave"]
        if not (0 <= bit < 64):
            errors.append(f"Flag {name} bit {bit} out of 64-bit range")
            continue
        if bit in bits_by_num:
            errors.append(f"Overlapping HV_WIN_FLAG bit {bit}: {bits_by_num[bit]} vs {name}")
        bits_by_num[bit] = name
        bits_by_name[name] = bit
        if wave == "wave11" and bit > 27:
            errors.append(f"Wave 11 flag {name} bit {bit} exceeds frozen limit 27")
        if wave in ("wave12", "wave13") and bit < 28:
            errors.append(f"{wave} flag {name} bit {bit} overlaps frozen Wave 11 bits 0..27")

    # 3. Boot profile exact bitmask consistency
    for pname, pcfg in spec["boot_profiles"].items():
        expected = _parse_int(pcfg["win_flags"])
        computed = 0
        for fname in pcfg["flag_names"]:
            if fname not in bits_by_name:
                errors.append(f"Boot profile {pname} references unknown flag {fname}")
            else:
                computed |= 1 << bits_by_name[fname]
        if computed != expected:
            errors.append(
                f"Boot profile {pname}: win_flags=0x{expected:016x} != OR(flag_names)=0x{computed:016x}"
            )

    # 4. ASIBOOT0 manifest invariants
    am = spec["asiboot0_manifest"]
    if am["magic"] != "ASIBOOT0" or int(am["header_size"]) != 160 or int(am["header_crc32_offset"]) != 80:
        errors.append("ASIBOOT0 manifest magic/header_size/header_crc32_offset invariant violated")
    seen_mf_bits: dict[int, str] = {}
    for mf in am["manifest_flags"]:
        bit = int(mf["bit"])
        name = mf["name"]
        if not (0 <= bit <= 15):
            errors.append(f"ASIBOOT0 manifest flag {name} bit {bit} violates low-16-only contract ([31:16] == 0)")
        if bit in seen_mf_bits:
            errors.append(f"Duplicate ASIBOOT0 manifest flag bit {bit}: {seen_mf_bits[bit]} vs {name}")
        seen_mf_bits[bit] = name

    # 5. EL2 Vault invariants
    vault = spec["el2_vault"]
    try:
        uuid.UUID(vault["gpt_type_guid"])
    except ValueError as exc:
        errors.append(f"Invalid el2_vault gpt_type_guid: {exc}")
    if int(vault["size_bytes"]) != 67108864:
        errors.append(f"el2_vault size_bytes={vault['size_bytes']} != 67108864 (64 MiB)")
    if len(vault["header_magic"].encode("ascii")) != 8:
        errors.append(f"el2_vault header_magic must be 8 ASCII bytes, got {vault['header_magic']!r}")

    # 6. Fixed MMIO non-overlap & SPI distinctness
    mmio = spec["fixed_mmio_and_spi"]["mmio"]
    ranges: list[tuple[str, int, int]] = []
    for mname, mcfg in mmio.items():
        base = _parse_int(mcfg["base"])
        size = _parse_int(mcfg["size"])
        if size <= 0:
            errors.append(f"MMIO {mname} has non-positive size {size}")
        ranges.append((mname, base, base + size))
    for i in range(len(ranges)):
        n1, a0, a1 = ranges[i]
        for j in range(i + 1, len(ranges)):
            n2, b0, b1 = ranges[j]
            if a0 < b1 and b0 < a1:
                errors.append(f"Fixed MMIO overlap: {n1} [0x{a0:x},0x{a1:x}) vs {n2} [0x{b0:x},0x{b1:x})")

    spis = spec["fixed_mmio_and_spi"]["spi"]
    seen_spis: dict[int, str] = {}
    for sname, sval in spis.items():
        iv = int(sval)
        if iv in seen_spis:
            errors.append(f"Duplicate fixed SPI {iv}: {seen_spis[iv]} vs {sname}")
        seen_spis[iv] = sname

    return errors


def verify_c_header_safety(content: str, rel_path: str) -> list[str]:
    """Enforce zero FPU tokens and zero banned C / heap allocation calls in generated C headers."""
    errors: list[str] = []
    fpu = sorted(set(_RE_FORBIDDEN_FPU.findall(content)))
    if fpu:
        errors.append(f"Generated C header {rel_path} contains forbidden FPU token(s): {', '.join(fpu)}")
    calls = sorted(set(_RE_FORBIDDEN_CALLS.findall(content)))
    if calls:
        errors.append(f"Generated C header {rel_path} contains banned C call(s): {', '.join(calls)}")
    heap = sorted(set(_RE_FORBIDDEN_HEAP_WORD.findall(content)))
    if heap:
        errors.append(f"Generated C header {rel_path} contains forbidden heap token(s): {', '.join(heap)}")
    return errors


def _render_common_c_defines(spec: dict[str, Any], *, u64_cast: bool = False) -> list[str]:
    """Render shared C macro blocks (HVC registry, HV_WIN_FLAG_*, profiles, ASIBOOT0, Vault, MMIO/SPI)."""
    lines: list[str] = []

    def emit_def(name: str, val_expr: str, comment: str = "") -> None:
        lines.append(f"#ifndef {name}")
        if comment:
            lines.append(f"#define {name:<42s} {val_expr} /* {comment} */")
        else:
            lines.append(f"#define {name:<42s} {val_expr}")
        lines.append("#endif")

    lines.append("/* ==========================================================================")
    lines.append(" * Schema Version")
    lines.append(" * ========================================================================== */")
    emit_def("ASIWIN_PLATFORM_ABI_SCHEMA_VERSION", f"{int(spec['schema_version'])}U")
    lines.append("")

    lines.append("/* ==========================================================================")
    lines.append(" * SMCCC Vendor HVC Registry (0xC6000000..0xC6000043 + 0x86000010)")
    lines.append(" * ========================================================================== */")
    for entry in spec["hvc_registry"]:
        hvc_id = _parse_int(entry["id"])
        val_lit = _fmt_hex32_c(hvc_id, u64=True)
        emit_def(entry["name"], val_lit, f"[{entry['subsystem']}] {entry['description']}")
        for alias in entry.get("aliases", []):
            emit_def(alias, val_lit, f"alias of {entry['name']} [{entry['subsystem']}]")
    lines.append("")

    lines.append("/* ==========================================================================")
    lines.append(" * 64-bit hv_win_init() Feature Flags (Wave 11 Bits 0..27 Frozen; Wave 12/13 Bits 28..34)")
    lines.append(" * ========================================================================== */")
    for entry in spec["hv_win_flags"]["bits"]:
        bit = int(entry["bit"])
        expr = f"(1ULL << {bit})"
        emit_def(entry["name"], expr, f"bit {bit} ({entry['wave']}): {entry['description']}")
    lines.append("")
    for mname, mhex in spec["hv_win_flags"]["masks"].items():
        emit_def(mname, _fmt_hex64_c(_parse_int(mhex)))
    lines.append("")

    lines.append("/* ==========================================================================")
    lines.append(" * Named Boot Profiles (explicit_win_flags)")
    lines.append(" * ========================================================================== */")
    for pname, pcfg in spec["boot_profiles"].items():
        val = _parse_int(pcfg["win_flags"])
        expr = f"((UINT64){_fmt_hex64_c(val)})" if u64_cast else _fmt_hex64_c(val)
        emit_def(pcfg["macro"], expr, f"{pname}: {pcfg['description']}")
    lines.append("")

    lines.append("/* ==========================================================================")
    lines.append(" * ASIBOOT0 Standalone Boot Manifest & Extensions")
    lines.append(" * ========================================================================== */")
    am = spec["asiboot0_manifest"]
    emit_def("ASIWIN_ASIBOOT0_MAGIC_STR", f'"{am["magic"]}"')
    emit_def("ASIWIN_ASIBOOT0_FORMAT_VERSION", f"{int(am['format_version'])}U")
    emit_def("ASIWIN_ASIBOOT0_LAYOUT_VERSION", f"{int(am['layout_version'])}U")
    emit_def("ASIWIN_ASIBOOT0_ALIGNMENT_BYTES", f"0x{int(am['alignment_bytes']):X}U")
    emit_def("ASIWIN_ASIBOOT0_MANIFEST_SIZE", f"{int(am['header_size'])}U")
    emit_def("ASIWIN_ASIBOOT0_HEADER_CRC32_OFFSET", f"{int(am['header_crc32_offset'])}U")
    emit_def("ASIWIN_ASIBOOT0_EXPLICIT_WIN_FLAGS_OFFSET", f"{int(am['explicit_win_flags_offset'])}U")
    emit_def("ASIWIN_ASIBOOT0_LOW16_FLAGS_MASK", _fmt_hex32_c(_parse_int(am["low16_flags_mask"])))
    for mf in am["manifest_flags"]:
        bit = int(mf["bit"])
        emit_def(f"ASIWIN_ASIBOOT0_{mf['name']}", f"(1U << {bit})", mf["description"])
    for ext_key, ecfg in am["extensions"].items():
        emit_def(f"ASIWIN_ASIBOOT0_EXT_{ext_key}_MAGIC_STR", f'"{ecfg["magic"]}"')
        emit_def(f"ASIWIN_ASIBOOT0_EXT_{ext_key}_SIZE", f"{int(ecfg['size'])}U")
        if "crc32_offset" in ecfg:
            emit_def(f"ASIWIN_ASIBOOT0_EXT_{ext_key}_CRC32_OFFSET", f"{int(ecfg['crc32_offset'])}U")
    lines.append("")

    lines.append("/* ==========================================================================")
    lines.append(" * EL2-Private Vault Partition (ASIWIN_EL2_VAULT)")
    lines.append(" * ========================================================================== */")
    vault = spec["el2_vault"]
    emit_def("ASIWIN_EL2_VAULT_GPT_TYPE_GUID_STR", f'"{vault["gpt_type_guid"]}"')
    emit_def("ASIWIN_EL2_VAULT_GPT_TYPE_GUID_INIT", _fmt_guid_c_init(vault["gpt_type_guid"]))
    emit_def("ASIWIN_EL2_VAULT_VOLUME_NAME", f'"{vault["volume_name"]}"')
    emit_def("ASIWIN_EL2_VAULT_SIZE_BYTES", f"{int(vault['size_bytes'])}ULL", "64 MiB")
    emit_def("ASIWIN_EL2_VAULT_HEADER_MAGIC_STR", f'"{vault["header_magic"]}"')
    emit_def("ASIWIN_EL2_VAULT_BLOCK_SIZE_BYTES", f"{int(vault['block_size_bytes'])}U")
    lines.append("")

    lines.append("/* ==========================================================================")
    lines.append(" * Fixed EL2 MMIO Windows, Wave 11 SENR Registers & Platform SPIs")
    lines.append(" * ========================================================================== */")
    mmio = spec["fixed_mmio_and_spi"]["mmio"]
    for mname, mcfg in mmio.items():
        emit_def(f"ASIWIN_MMIO_{mname}_BASE", _fmt_hex64_c(_parse_int(mcfg["base"])), mcfg["description"])
        emit_def(f"ASIWIN_MMIO_{mname}_SIZE", _fmt_hex64_c(_parse_int(mcfg["size"])))
        if mname == "TPM0":
            emit_def("ASIWIN_MMIO_TPM0_CTRL_AREA_OFFSET", f"0x{_parse_int(mcfg['control_area_offset']):X}U")
            emit_def("ASIWIN_MMIO_TPM0_DATA_BUF_OFFSET", f"0x{_parse_int(mcfg['data_buffer_offset']):X}U")
            emit_def("ASIWIN_MMIO_TPM0_DATA_BUF_SIZE", f"0x{_parse_int(mcfg['data_buffer_size']):X}U")
            emit_def("ASIWIN_MMIO_TPM0_RESERVED_END", _fmt_hex64_c(_parse_int(mcfg["reserved_end"])))
        elif mname == "SENR":
            emit_def("ASIWIN_MMIO_SENR_STAGE2_PAGE_SIZE", _fmt_hex64_c(_parse_int(mcfg["stage2_page_size"])))
            for rname, rval in mcfg["wave11_registers"].items():
                emit_def(f"ASIWIN_SENR_REG_{rname}", f"0x{_parse_int(rval):X}U")
        elif mname == "CPPC":
            emit_def("ASIWIN_MMIO_CPPC_CPU_STRIDE", f"0x{_parse_int(mcfg['cpu_stride']):X}U")
    lines.append("")
    for sname, sval in spec["fixed_mmio_and_spi"]["spi"].items():
        emit_def(f"ASIWIN_{sname}", f"{int(sval)}U")
    emit_def(
        "ASIWIN_AGX_RESERVED_VMID",
        f"{int(spec['fixed_mmio_and_spi']['gpu_vmid']['agx_uat_tlbi_reserved_vmid'])}U",
        "VMID 0 strictly reserved for AGX UAT TLBI",
    )

    return lines


def render_uefi_header(spec: dict[str, Any]) -> str:
    """Render EDK2 / UEFI compatible AsiWinPlatformAbiGen.h (UINT64/ULL)."""
    lines: list[str] = [
        "/** @file",
        "  AUTO-GENERATED FROM specs/platform_abi.json by tools/gen_platform_abi.py.",
        "  DO NOT EDIT MANUALLY — run `python3 tools/gen_platform_abi.py --generate`.",
        "",
        "  UEFI / EDK2 Platform ABI Contract Constants (UINT64 / ULL).",
        "",
        "  SPDX-License-Identifier: BSD-2-Clause-Patent",
        "**/",
        "",
        "#ifndef ASI_WIN_PLATFORM_ABI_GEN_H_",
        "#define ASI_WIN_PLATFORM_ABI_GEN_H_",
        "",
        "#ifndef ASIWIN_ABI_NO_EDK2_BASE",
        "#include <Base.h>",
        "#else",
        "#include <stdint.h>",
        "#ifndef UINT64",
        "typedef uint64_t UINT64;",
        "#endif",
        "#ifndef UINT32",
        "typedef uint32_t UINT32;",
        "#endif",
        "#endif",
        "",
        "typedef UINT64 ASIWIN_HVC_ID;",
        "typedef UINT64 ASIWIN_WIN_FLAGS;",
        "",
    ]
    lines.extend(_render_common_c_defines(spec, u64_cast=True))
    lines.extend([
        "",
        "#ifdef STATIC_ASSERT",
        "STATIC_ASSERT (HV_WIN_HVC_CAM_CTRL == 0xC6000039ULL, \"0xC6000039 is Camera ISP ONLY\");",
        "STATIC_ASSERT (HV_WIN_HVC_NVRAM == 0xC6000040ULL, \"0xC6000040 is EL2 Auth NVRAM\");",
        "STATIC_ASSERT (ASI_NVVARS_RUNTIME_HVC_ID == HV_WIN_HVC_NVRAM, \"NVRAM HVC alias parity\");",
        "STATIC_ASSERT (HV_WIN_HVC_CAM_CTRL != ASI_NVVARS_RUNTIME_HVC_ID, \"Camera/NVRAM HVC collision forbidden\");",
        "STATIC_ASSERT ((ASIWIN_ASIBOOT0_FLAG_ED25519_SIG & 0xFFFF0000U) == 0U, \"ASISIG00 flag must stay in low 16 bits\");",
        "STATIC_ASSERT ((ASIWIN_ASIBOOT0_FLAG_AB_SLOT_META & 0xFFFF0000U) == 0U, \"A/B slot flag must stay in low 16 bits\");",
        "#endif",
        "",
        "#endif /* ASI_WIN_PLATFORM_ABI_GEN_H_ */",
        "",
    ])
    return "\n".join(lines)


def render_wdk_header(spec: dict[str, Any]) -> str:
    """Render Windows Driver Kit (WDK) compatible asiwin_platform_abi_gen.h."""
    lines: list[str] = [
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */",
        "/*",
        " * AUTO-GENERATED FROM specs/platform_abi.json by tools/gen_platform_abi.py.",
        " * DO NOT EDIT MANUALLY — run `python3 tools/gen_platform_abi.py --generate`.",
        " *",
        " * Windows ARM64 WDK / Kernel & Host-Test Platform ABI Constants.",
        " */",
        "",
        "#ifndef ASIWIN_PLATFORM_ABI_GEN_H_",
        "#define ASIWIN_PLATFORM_ABI_GEN_H_",
        "",
        "#include <stdint.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        "#if defined(C_ASSERT)",
        "#define ASIWIN_ABI_STATIC_ASSERT(expr, msg) C_ASSERT(expr)",
        "#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L",
        "#define ASIWIN_ABI_STATIC_ASSERT(expr, msg) _Static_assert(expr, msg)",
        "#else",
        "#define ASIWIN_ABI_STATIC_ASSERT(expr, msg) typedef char asiwin_abi_sa_##__LINE__[(expr) ? 1 : -1]",
        "#endif",
        "",
    ]
    lines.extend(_render_common_c_defines(spec, u64_cast=False))
    lines.extend([
        "",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_HVC_CAM_CTRL == 0xC6000039ULL, \"0xC6000039 is Camera ISP ONLY\");",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_HVC_NVRAM == 0xC6000040ULL, \"0xC6000040 is EL2 Auth NVRAM\");",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_HVC_CAM_CTRL != HV_WIN_HVC_NVRAM, \"Camera/NVRAM HVC collision forbidden\");",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_BOOT_PROFILE_WAVE11 == 0x0000000001CF13BFULL, \"Wave 11 profile frozen\");",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_BOOT_PROFILE_WAVE11_DIRECT_ICC == 0x0000000003CF13BFULL, \"Wave 11 Direct ICC profile frozen\");",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_BOOT_PROFILE_WAVE12_GAMING_WX == 0x0000000793CF13BFULL, \"Wave 12 Gaming WX profile\");",
        "ASIWIN_ABI_STATIC_ASSERT(HV_WIN_BOOT_PROFILE_WAVE13_SECURITY_NV2 == 0x00000007F3CF13BFULL, \"Wave 13 Security NV2 profile\");",
        "ASIWIN_ABI_STATIC_ASSERT(ASIWIN_MMIO_TPM0_RESERVED_END <= ASIWIN_MMIO_SENR_BASE, \"TPM0 and SENR disjoint\");",
        "ASIWIN_ABI_STATIC_ASSERT(ASIWIN_AGX_RESERVED_VMID == 0U, \"VMID 0 reserved for AGX UAT TLBI\");",
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
        "#endif /* ASIWIN_PLATFORM_ABI_GEN_H_ */",
        "",
    ])
    return "\n".join(lines)


def render_el2_header(spec: dict[str, Any]) -> str:
    """Render freestanding C11 / m1n1 EL2 compatible hv_win_abi_gen.h."""
    lines: list[str] = [
        "/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */",
        "/*",
        " * AUTO-GENERATED FROM specs/platform_abi.json by tools/gen_platform_abi.py.",
        " * DO NOT EDIT MANUALLY — run `python3 tools/gen_platform_abi.py --generate`.",
        " *",
        " * Freestanding C11 / m1n1 EL2 Security & Hypervisor ABI Constants.",
        " */",
        "",
        "#ifndef HV_WIN_ABI_GEN_H",
        "#define HV_WIN_ABI_GEN_H",
        "",
        "#include <stdint.h>",
        "",
    ]
    lines.extend(_render_common_c_defines(spec, u64_cast=False))
    lines.extend([
        "",
        "/* Compile-time ABI Anti-Regression Invariants */",
        "_Static_assert(HV_WIN_HVC_CAM_CTRL == 0xC6000039ULL,",
        "               \"0xC6000039 is exclusively HV_WIN_HVC_CAM_CTRL (Camera ISP)\");",
        "_Static_assert(HV_WIN_HVC_NVRAM == 0xC6000040ULL &&",
        "                   ASI_NVVARS_RUNTIME_HVC_ID == HV_WIN_HVC_NVRAM,",
        "               \"0xC6000040 is exclusively HV_WIN_HVC_NVRAM / ASI_NVVARS_RUNTIME_HVC_ID\");",
        "_Static_assert(HV_WIN_HVC_CAM_CTRL != HV_WIN_HVC_NVRAM,",
        "               \"Camera ISP and UEFI NVRAM HVC IDs must never collide\");",
        "_Static_assert(HV_WIN_HVC_BLACKBOX == 0xC6000041ULL &&",
        "                   HV_WIN_HVC_BOOT_HEALTH == 0xC6000042ULL &&",
        "                   HV_WIN_HVC_NV2_CTRL == 0xC6000043ULL,",
        "               \"Wave 12/13 HVC IDs 0xC6000041..0xC6000043 frozen\");",
        "_Static_assert(((HV_WIN_FLAGS_WAVE12_SECURITY_MASK | HV_WIN_FLAGS_WAVE13_NV2_MASK) &",
        "                HV_WIN_FLAGS_WAVE11_FROZEN_MASK) == 0ULL,",
        "               \"Wave 12/13 flags (bits >= 28) must never overlap frozen Wave 11 bits 0..27\");",
        "_Static_assert((HV_WIN_FLAGS_WAVE12_SECURITY_MASK & HV_WIN_FLAGS_WAVE13_NV2_MASK) == 0ULL,",
        "               \"Wave 12 security and Wave 13 NV2 flag masks must be disjoint\");",
        "_Static_assert(HV_WIN_BOOT_PROFILE_WAVE11 == 0x0000000001CF13BFULL &&",
        "                   HV_WIN_BOOT_PROFILE_WAVE11_DIRECT_ICC == 0x0000000003CF13BFULL &&",
        "                   HV_WIN_BOOT_PROFILE_WAVE12_GAMING_WX == 0x0000000793CF13BFULL &&",
        "                   HV_WIN_BOOT_PROFILE_WAVE13_SECURITY_NV2 == 0x00000007F3CF13BFULL,",
        "               \"Named boot profile bitmasks must match platform_abi.json exactly\");",
        "_Static_assert(ASIWIN_ASIBOOT0_MANIFEST_SIZE == 160U &&",
        "                   ASIWIN_ASIBOOT0_HEADER_CRC32_OFFSET == 80U &&",
        "                   ASIWIN_ASIBOOT0_EXT_ASISIG00_SIZE == 160U,",
        "               \"ASIBOOT0 manifest and ASISIG00 binary sizes frozen\");",
        "_Static_assert(((ASIWIN_ASIBOOT0_FLAG_ED25519_SIG | ASIWIN_ASIBOOT0_FLAG_AB_SLOT_META) &",
        "                ~ASIWIN_ASIBOOT0_LOW16_FLAGS_MASK) == 0U,",
        "               \"ASIBOOT0 Ed25519 and A/B flags must stay inside low 16 bits [15:0]\");",
        "_Static_assert(ASIWIN_EL2_VAULT_SIZE_BYTES == 67108864ULL,",
        "               \"ASIWIN_EL2_VAULT size must be exactly 64 MiB\");",
        "_Static_assert(ASIWIN_MMIO_TPM0_BASE + ASIWIN_MMIO_TPM0_SIZE <= ASIWIN_MMIO_TPM0_RESERVED_END &&",
        "                   ASIWIN_MMIO_TPM0_RESERVED_END <= ASIWIN_MMIO_SENR_BASE &&",
        "                   ASIWIN_MMIO_SENR_BASE + ASIWIN_MMIO_SENR_SIZE <= ASIWIN_MMIO_CPPC_BASE &&",
        "                   ASIWIN_MMIO_CPPC_BASE + ASIWIN_MMIO_CPPC_SIZE <= ASIWIN_MMIO_VUART0_BASE,",
        "               \"Fixed EL2 MMIO windows (TPM0, SENR, CPPC, VUART0) must be ordered and disjoint\");",
        "_Static_assert(ASIWIN_SENR_REG_THERM_CAP_PCT == 0x68U &&",
        "                   ASIWIN_SENR_REG_STANDBY_FLOOR == 0x6CU &&",
        "                   ASIWIN_SENR_REG_SENR_CAPS == 0x70U,",
        "               \"Wave 11 SENR +0x68/+0x6C/+0x70 ABI offsets frozen\");",
        "_Static_assert(ASIWIN_AGX0_SPI == 714U && ASIWIN_CAM0_SPI == 715U &&",
        "                   ASIWIN_GED0_SPI == 716U && ASIWIN_VUART0_SPI == 717U,",
        "               \"Fixed platform SPIs 714..717 frozen\");",
        "_Static_assert(ASIWIN_AGX_RESERVED_VMID == 0U,",
        "               \"VMID 0 must stay strictly reserved for AGX UAT TLBI\");",
        "",
        "#endif /* HV_WIN_ABI_GEN_H */",
        "",
    ])
    return "\n".join(lines)


def render_python_module(spec: dict[str, Any]) -> str:
    """Render stdlib-only Python constants module hypervisor/asiwin_platform_abi_gen.py."""
    lines: list[str] = [
        '"""AUTO-GENERATED FROM specs/platform_abi.json by tools/gen_platform_abi.py.',
        "",
        "DO NOT EDIT MANUALLY — run `python3 tools/gen_platform_abi.py --generate`.",
        '"""',
        "from __future__ import annotations",
        "",
        f"SCHEMA_VERSION: int = {int(spec['schema_version'])}",
        "",
        "# ==========================================================================",
        "# SMCCC Vendor HVC Registry (0xC6000000..0xC6000043 + 0x86000010)",
        "# ==========================================================================",
    ]

    for entry in spec["hvc_registry"]:
        hvc_id = _parse_int(entry["id"])
        lines.append(f"{entry['name']}: int = 0x{hvc_id:08X}")
        for alias in entry.get("aliases", []):
            lines.append(f"{alias}: int = 0x{hvc_id:08X}")

    lines.append("")
    lines.append("HVC_REGISTRY: dict[int, dict[str, object]] = {")
    for entry in spec["hvc_registry"]:
        hvc_id = _parse_int(entry["id"])
        aliases_tup = tuple(entry.get("aliases", []))
        lines.append(
            f"    0x{hvc_id:08X}: {{"
            f'"name": {entry["name"]!r}, '
            f'"aliases": {aliases_tup!r}, '
            f'"subsystem": {entry["subsystem"]!r}, '
            f'"wave": {entry["wave"]!r}'
            "},"
        )
    lines.append("}")
    lines.append("")

    lines.append("# ==========================================================================")
    lines.append("# 64-bit hv_win_init() Feature Flags (Wave 11 0..27 Frozen; Wave 12/13 28..34)")
    lines.append("# ==========================================================================")
    for entry in spec["hv_win_flags"]["bits"]:
        bit = int(entry["bit"])
        lines.append(f"{entry['name']}: int = 1 << {bit}")
    lines.append("")
    for mname, mhex in spec["hv_win_flags"]["masks"].items():
        lines.append(f"{mname}: int = 0x{_parse_int(mhex):016X}")
    lines.append("")

    lines.append("# ==========================================================================")
    lines.append("# Named Boot Profiles (explicit_win_flags)")
    lines.append("# ==========================================================================")
    for pname, pcfg in spec["boot_profiles"].items():
        val = _parse_int(pcfg["win_flags"])
        lines.append(f"BOOT_PROFILE_{pname.upper()}: int = 0x{val:016X}")
    lines.append("")
    lines.append("BOOT_PROFILES: dict[str, int] = {")
    for pname, pcfg in spec["boot_profiles"].items():
        val = _parse_int(pcfg["win_flags"])
        lines.append(f"    {pname!r}: 0x{val:016X},")
    lines.append("}")
    lines.append("")

    lines.append("# ==========================================================================")
    lines.append("# ASIBOOT0 Standalone Boot Manifest & Extensions")
    lines.append("# ==========================================================================")
    am = spec["asiboot0_manifest"]
    lines.append(f"ASIBOOT0_MAGIC: bytes = {am['magic'].encode('ascii')!r}")
    lines.append(f"ASIBOOT0_FORMAT_VERSION: int = {int(am['format_version'])}")
    lines.append(f"ASIBOOT0_LAYOUT_VERSION: int = {int(am['layout_version'])}")
    lines.append(f"ASIBOOT0_ALIGNMENT_BYTES: int = 0x{int(am['alignment_bytes']):X}")
    lines.append(f"ASIBOOT0_MANIFEST_SIZE: int = {int(am['header_size'])}")
    lines.append(f"ASIBOOT0_HEADER_CRC32_OFFSET: int = {int(am['header_crc32_offset'])}")
    lines.append(f"ASIBOOT0_EXPLICIT_WIN_FLAGS_OFFSET: int = {int(am['explicit_win_flags_offset'])}")
    lines.append(f"ASIBOOT0_LOW16_FLAGS_MASK: int = 0x{_parse_int(am['low16_flags_mask']):08X}")
    for mf in am["manifest_flags"]:
        bit = int(mf["bit"])
        lines.append(f"ASIBOOT0_{mf['name']}: int = 1 << {bit}")
    for ext_key, ecfg in am["extensions"].items():
        lines.append(f"ASIBOOT0_EXT_{ext_key}_MAGIC: bytes = {ecfg['magic'].encode('ascii')!r}")
        lines.append(f"ASIBOOT0_EXT_{ext_key}_SIZE: int = {int(ecfg['size'])}")
        if "crc32_offset" in ecfg:
            lines.append(f"ASIBOOT0_EXT_{ext_key}_CRC32_OFFSET: int = {int(ecfg['crc32_offset'])}")
    lines.append("")

    lines.append("# ==========================================================================")
    lines.append("# EL2-Private Vault Partition (ASIWIN_EL2_VAULT)")
    lines.append("# ==========================================================================")
    vault = spec["el2_vault"]
    lines.append(f"EL2_VAULT_GPT_TYPE_GUID: str = {vault['gpt_type_guid']!r}")
    lines.append(f"EL2_VAULT_VOLUME_NAME: str = {vault['volume_name']!r}")
    lines.append(f"EL2_VAULT_SIZE_BYTES: int = {int(vault['size_bytes'])}")
    lines.append(f"EL2_VAULT_HEADER_MAGIC: bytes = {vault['header_magic'].encode('ascii')!r}")
    lines.append(f"EL2_VAULT_BLOCK_SIZE_BYTES: int = {int(vault['block_size_bytes'])}")
    lines.append("")

    lines.append("# ==========================================================================")
    lines.append("# Fixed EL2 MMIO Windows, Wave 11 SENR Registers & Platform SPIs")
    lines.append("# ==========================================================================")
    mmio = spec["fixed_mmio_and_spi"]["mmio"]
    for mname, mcfg in mmio.items():
        lines.append(f"MMIO_{mname}_BASE: int = 0x{_parse_int(mcfg['base']):09X}")
        lines.append(f"MMIO_{mname}_SIZE: int = 0x{_parse_int(mcfg['size']):X}")
        if mname == "TPM0":
            lines.append(f"MMIO_TPM0_CTRL_AREA_OFFSET: int = 0x{_parse_int(mcfg['control_area_offset']):X}")
            lines.append(f"MMIO_TPM0_DATA_BUF_OFFSET: int = 0x{_parse_int(mcfg['data_buffer_offset']):X}")
            lines.append(f"MMIO_TPM0_DATA_BUF_SIZE: int = 0x{_parse_int(mcfg['data_buffer_size']):X}")
            lines.append(f"MMIO_TPM0_RESERVED_END: int = 0x{_parse_int(mcfg['reserved_end']):09X}")
        elif mname == "SENR":
            lines.append(f"MMIO_SENR_STAGE2_PAGE_SIZE: int = 0x{_parse_int(mcfg['stage2_page_size']):X}")
            for rname, rval in mcfg["wave11_registers"].items():
                lines.append(f"SENR_REG_{rname}: int = 0x{_parse_int(rval):X}")
        elif mname == "CPPC":
            lines.append(f"MMIO_CPPC_CPU_STRIDE: int = 0x{_parse_int(mcfg['cpu_stride']):X}")
    lines.append("")
    for sname, sval in spec["fixed_mmio_and_spi"]["spi"].items():
        lines.append(f"{sname}: int = {int(sval)}")
    lines.append(
        f"AGX_RESERVED_VMID: int = {int(spec['fixed_mmio_and_spi']['gpu_vmid']['agx_uat_tlbi_reserved_vmid'])}"
    )
    lines.append("")
    return "\n".join(lines)


def render_all_targets(spec: dict[str, Any]) -> dict[str, str]:
    """Render all 4 target files and validate internal spec + C header safety invariants."""
    spec_errors = validate_platform_abi(spec)
    if spec_errors:
        raise ValueError("Invalid platform_abi.json:\n  - " + "\n  - ".join(spec_errors))

    rendered = {
        TARGET_UEFI_H: render_uefi_header(spec),
        TARGET_WDK_H: render_wdk_header(spec),
        TARGET_EL2_H: render_el2_header(spec),
        TARGET_PY: render_python_module(spec),
    }

    safety_errors: list[str] = []
    for rel in C_HEADER_TARGETS:
        safety_errors.extend(verify_c_header_safety(rendered[rel], rel))
    if safety_errors:
        raise ValueError("Generated C header safety failure:\n  - " + "\n  - ".join(safety_errors))

    return rendered


def generate_targets(
    *,
    spec_path: Path = DEFAULT_SPEC_PATH,
    repo_root: Path = W11_ROOT,
) -> list[Path]:
    spec = load_platform_abi(spec_path)
    rendered = render_all_targets(spec)
    written: list[Path] = []
    for rel, content in rendered.items():
        out_path = repo_root / rel
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(content, encoding="utf-8", newline="\n")
        written.append(out_path)
    return written


def check_targets(
    *,
    spec_path: Path = DEFAULT_SPEC_PATH,
    repo_root: Path = W11_ROOT,
) -> tuple[bool, list[str]]:
    """Verify all 4 generated files exist, match specs/platform_abi.json exactly, and pass safety scans."""
    errors: list[str] = []
    if not spec_path.is_file():
        return False, [f"Missing platform ABI spec: {spec_path}"]

    try:
        spec = load_platform_abi(spec_path)
    except Exception as exc:
        return False, [f"Failed to parse {spec_path}: {exc}"]

    spec_errors = validate_platform_abi(spec)
    if spec_errors:
        errors.extend(spec_errors)
        return False, errors

    try:
        rendered = render_all_targets(spec)
    except ValueError as exc:
        return False, [str(exc)]

    for rel, expected in rendered.items():
        target_path = repo_root / rel
        if not target_path.is_file():
            errors.append(f"Missing generated ABI artifact: {rel} (run tools/gen_platform_abi.py --generate)")
            continue
        actual = target_path.read_text(encoding="utf-8", errors="replace")
        if rel in C_HEADER_TARGETS:
            errors.extend(verify_c_header_safety(actual, rel))
        if actual != expected:
            errors.append(
                f"ABI codegen drift detected in {rel} (run `python3 tools/gen_platform_abi.py --generate`)"
            )

    return not errors, errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate or verify synced AsiWin Platform ABI headers and Python constants."
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--generate", action="store_true", help="Generate all 4 ABI target files from specs/platform_abi.json")
    mode.add_argument("--check", action="store_true", help="Verify all 4 ABI target files are strictly in sync (exit non-zero on drift)")
    parser.add_argument("--spec", type=Path, default=DEFAULT_SPEC_PATH, help="Override path to platform_abi.json")
    parser.add_argument("--root", type=Path, default=W11_ROOT, help="Override repository root directory")
    args = parser.parse_args(argv)

    if args.generate:
        try:
            written = generate_targets(spec_path=args.spec, repo_root=args.root)
        except Exception as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 1
        for p in written:
            try:
                disp = p.relative_to(args.root).as_posix()
            except ValueError:
                disp = str(p)
            print(f"GENERATED: {disp}")
        return 0

    ok, errors = check_targets(spec_path=args.spec, repo_root=args.root)
    if ok:
        print(f"OK: all {len(ALL_TARGETS)} Platform ABI targets in sync with {args.spec.name}")
        return 0
    for err in errors:
        print(f"DRIFT/ERROR: {err}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())

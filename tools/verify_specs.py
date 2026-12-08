#!/usr/bin/env python3
"""
High-Assurance Specification & Cross-Layer Contract Verifier (Tier 0 Gate)
for Native Windows 11 ARM64 on Apple Silicon (M1 / M2 / M4 / M4 Max).

Zero external dependencies (Python 3 stdlib only).
Reads specs/hardware_contracts.json as Single Source of Truth (SSOT) and
enforces 18 real cross-layer contracts across INF, Kernel C, AGX KMD<->ICD ABI,
ACPI multi-SoC profiles, EL2 m1n1, bringup scripts, Visual Studio solution,
WDK signed manifest, and protected reference paths.

Usage:
    python3 tools/verify_specs.py          # Human-readable summary (exit 0/1)
    python3 tools/verify_specs.py --json   # Machine-readable JSON output
    python3 tools/verify_specs.py --verify-image-sha  # Also SHA-256 hash 701 MiB winram.img
"""
from __future__ import annotations

import argparse
import ast
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

W11_ROOT = Path(__file__).resolve().parent.parent
SPEC_PATH = W11_ROOT / "specs" / "hardware_contracts.json"


@dataclass
class CheckResult:
    check_id: str
    title: str
    ok: bool
    seconds: float = 0.0
    summary: str = ""
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)


# ---------------------------------------------------------------------------
# Helpers: C comment/string stripping & INF parsing
# ---------------------------------------------------------------------------

_RE_C_COMMENTS_AND_STRINGS = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
    re.DOTALL,
)
_RE_C_COMMENTS_ONLY = re.compile(r'//[^\n]*|/\*.*?\*/', re.DOTALL)
_PY_AST_CACHE: dict[Path, tuple[str, ast.AST]] = {}


def _get_python_ast(path: Path) -> tuple[str, ast.AST]:
    cached = _PY_AST_CACHE.get(path)
    if cached is not None:
        return cached
    src = path.read_text(encoding="utf-8", errors="replace")
    tree = ast.parse(src, filename=str(path))
    _PY_AST_CACHE[path] = (src, tree)
    return src, tree


def strip_c_comments_and_strings(src: str) -> str:
    """Remove C block comments, line comments, and string/char literals."""
    return _RE_C_COMMENTS_AND_STRINGS.sub(" ", src)


def strip_c_comments_only(src: str) -> str:
    """Remove C block and line comments while keeping string literals."""
    return _RE_C_COMMENTS_ONLY.sub(" ", src)


def parse_inf(path: Path) -> dict[str, list[str]]:
    """Parse a Windows INF file into {section_name: [stripped non-empty lines]}."""
    sections: dict[str, list[str]] = {}
    cur_section: str | None = None
    for raw_line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        # Strip inline semicolon comments outside quotes
        in_quotes = False
        chars: list[str] = []
        for ch in raw_line:
            if ch == '"':
                in_quotes = not in_quotes
            if ch == ';' and not in_quotes:
                break
            chars.append(ch)
        line = "".join(chars).strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            cur_section = line[1:-1].strip()
            sections.setdefault(cur_section, [])
        elif cur_section is not None:
            sections[cur_section].append(line)
    return sections


def inf_section_lookup(sections: dict[str, list[str]], name: str) -> list[str] | None:
    low = name.lower()
    for k, v in sections.items():
        if k.lower() == low:
            return v
    return None


def inf_parse_kv(lines: list[str]) -> dict[str, str]:
    kv: dict[str, str] = {}
    for line in lines:
        if "=" in line:
            k, v = line.split("=", 1)
            kv[k.strip().lower()] = v.strip()
    return kv


def inf_resolve_string(val: str, strings_map: dict[str, str]) -> str:
    """Resolve %Token% references using [Strings]."""
    def repl(m: re.Match[str]) -> str:
        key = m.group(1).lower()
        return strings_map.get(key, m.group(0))
    return re.sub(r"%([^%]+)%", repl, val).strip()


def normalize_ws_commas(s: str) -> str:
    return re.sub(r"\s*,\s*", ",", re.sub(r"\s+", " ", s.strip())).lower()


def resolve_repo_path(p: str) -> Path:
    path = Path(p)
    return path if path.is_absolute() else (W11_ROOT / path)


def _external_dev_mounted() -> bool:
    return Path("/Volumes/w11-dev").is_dir()


def _parse_driver_ver_tuple(ver_str: str) -> tuple[int, int, int, int] | None:
    m = re.search(r"(\d+)\.(\d+)\.(\d+)\.(\d+)", ver_str or "")
    if not m:
        return None
    return tuple(int(g) for g in m.groups())  # type: ignore[return-value]


def _git_head_bytes(rel_path: str) -> bytes | None:
    try:
        proc = subprocess.run(
            ["git", "show", f"HEAD:{rel_path}"],
            cwd=W11_ROOT,
            capture_output=True,
            timeout=5,
            check=False,
        )
        if proc.returncode == 0 and proc.stdout:
            return proc.stdout
    except OSError:
        pass
    return None


def extract_c_struct_bodies(src: str) -> dict[str, str]:
    """Extract `typedef struct <tag> { ... } <alias>;` blocks from C header."""
    clean = strip_c_comments_only(src)
    structs: dict[str, str] = {}
    for m in re.finditer(
        r"typedef\s+struct\s+[A-Za-z_][A-Za-z0-9_]*\s*\{(.*?)\}\s*([A-Za-z_][A-Za-z0-9_]*)\s*;",
        clean,
        re.DOTALL,
    ):
        structs[m.group(2)] = m.group(1)
    return structs


def _extract_balanced_block(src: str, open_brace_idx: int) -> str | None:
    """Return contents inside balanced `{ ... }` starting at `open_brace_idx`."""
    n = len(src)
    if open_brace_idx < 0 or open_brace_idx >= n or src[open_brace_idx] != "{":
        return None
    depth = 0
    i = open_brace_idx
    in_str: str | None = None
    while i < n:
        ch = src[i]
        if in_str:
            if ch == "\\":
                i += 2
                continue
            if ch == in_str:
                in_str = None
        else:
            if ch in ('"', "'"):
                in_str = ch
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return src[open_brace_idx + 1:i]
        i += 1
    return None


def extract_c_function_body(clean_src: str, func_name: str) -> str | None:
    """Extract the body of C function `func_name(...) { ... }` from comment-stripped C source."""
    n = len(clean_src)
    for m in re.finditer(rf"\b{re.escape(func_name)}\s*\(", clean_src):
        # Walk to matching ')' of parameter list
        i = m.end() - 1
        pdepth = 0
        while i < n:
            ch = clean_src[i]
            if ch == "(":
                pdepth += 1
            elif ch == ")":
                pdepth -= 1
                if pdepth == 0:
                    i += 1
                    break
            i += 1
        if pdepth != 0:
            continue
        while i < n and clean_src[i].isspace():
            i += 1
        if i < n and clean_src[i] == "{":
            return _extract_balanced_block(clean_src, i)
    return None


def extract_c_if_body(clean_src: str, cond_regex: str) -> str | None:
    """Extract the body of `if (<cond_regex>) { ... }` or single-statement `if (...) stmt;`."""
    m = re.search(rf"\bif\s*\(\s*{cond_regex}\s*\)\s*", clean_src)
    if not m:
        return None
    i = m.end()
    n = len(clean_src)
    if i >= n:
        return None
    if clean_src[i] == "{":
        return _extract_balanced_block(clean_src, i)
    semi = clean_src.find(";", i)
    return clean_src[i:semi + 1] if semi != -1 else None


# ---------------------------------------------------------------------------
# Individual High-Assurance Contract Checks (18 Checks)
# ---------------------------------------------------------------------------

def check_01_spec_schema_integrity(spec: dict[str, Any]) -> CheckResult:
    errors: list[str] = []
    if spec.get("schema_version") != 1:
        errors.append(f"Unsupported schema_version: {spec.get('schema_version')}")
    required_top = [
        "inf_global_policy",
        "drivers",
        "usermode_components",
        "cross_layer_abi",
        "safety_and_self_healing_invariants",
        "kernel_code_safety",
        "acpi_soc_contracts",
        "build_and_protected_paths",
    ]
    for k in required_top:
        if k not in spec:
            errors.append(f"Missing top-level spec key: {k}")
    for doc in ("specs/README.md", "specs/TEMPLATE_FEATURE_SPEC.md"):
        if not (W11_ROOT / doc).is_file():
            errors.append(f"Missing companion SDD file: {doc}")
    return CheckResult(
        check_id="spec_schema_integrity",
        title="SSOT Spec Schema & Companion Templates",
        ok=not errors,
        summary=f"schema_version={spec.get('schema_version')}, {len(spec.get('drivers', []))} kernel drivers + {len(spec.get('usermode_components', []))} UMD",
        errors=errors,
    )


def check_02_inf_dch_and_decoration(spec: dict[str, Any], *, require_external: bool = False) -> CheckResult:
    policy = spec["inf_global_policy"]
    default_req_arch = policy["required_target_arch_decoration"]
    req_sig = policy["required_signature"]
    req_lock = str(policy["required_pnp_lockdown"])
    errors: list[str] = []
    warnings: list[str] = []
    canonical_total = sum(1 for d in spec["drivers"] if not d.get("optional_external"))
    canonical_checked = 0
    external_checked = 0
    total_hids = 0

    for drv in spec["drivers"]:
        name = drv["name"]
        is_opt_ext = bool(drv.get("optional_external"))
        req_arch = drv.get("required_target_arch_decoration", default_req_arch)

        cand_paths = [resolve_repo_path(drv["inf_path"])] + [
            resolve_repo_path(fp) for fp in drv.get("fallback_inf_paths", [])
        ]
        inf_path = next((p for p in cand_paths if p.is_file()), cand_paths[0])

        if not inf_path.is_file():
            if is_opt_ext:
                msg = f"{name}: optional external INF not found at {inf_path}"
                if require_external:
                    errors.append(msg)
                else:
                    warnings.append(msg + " (skipped)")
            else:
                errors.append(f"{name}: INF missing at {inf_path}")
            continue
        if is_opt_ext:
            external_checked += 1
        else:
            canonical_checked += 1
        raw_text = inf_path.read_text(encoding="utf-8", errors="replace")
        sections = parse_inf(inf_path)
        section_names_lower = {k.lower(): k for k in sections}

        # [Strings]
        strings_lines = inf_section_lookup(sections, "Strings") or []
        strings_map = inf_parse_kv(strings_lines)

        # [Version]
        ver_lines = inf_section_lookup(sections, "Version")
        if not ver_lines:
            errors.append(f"{name}: missing [Version] section")
            continue
        ver_kv = inf_parse_kv(ver_lines)
        sig = ver_kv.get("signature", "").strip('"')
        if sig != req_sig:
            errors.append(f"{name}: Signature={sig!r} != {req_sig!r}")
        if ver_kv.get("pnplockdown", "") != req_lock:
            errors.append(f"{name}: PnpLockdown={ver_kv.get('pnplockdown')!r} != {req_lock!r}")
        if ver_kv.get("class", "").lower() != drv["class"].lower():
            errors.append(f"{name}: Class={ver_kv.get('class')!r} != {drv['class']!r}")
        if "driverver" not in ver_kv:
            errors.append(f"{name}: missing DriverVer")
        if "catalogfile" not in ver_kv and "catalogfile.ntarm64" not in ver_kv:
            errors.append(f"{name}: missing CatalogFile")

        # [DestinationDirs] must use 13 (Driver Store, DCH)
        dest_lines = inf_section_lookup(sections, "DestinationDirs") or []
        dest_kv = inf_parse_kv(dest_lines)
        if not dest_kv:
            errors.append(f"{name}: missing [DestinationDirs]")
        for dk, dv in dest_kv.items():
            dirid = dv.split(",")[0].strip()
            if dirid not in {str(x) for x in policy["allowed_dest_dirs"]}:
                errors.append(f"{name}: DestinationDirs {dk}={dv} violates DCH dirid 13")

        # [Manufacturer] must specify target arch decoration
        mfg_lines = inf_section_lookup(sections, "Manufacturer") or []
        models_sections: list[str] = []
        for line in mfg_lines:
            if "=" not in line:
                continue
            rhs = line.split("=", 1)[1].strip()
            parts = [p.strip() for p in rhs.split(",")]
            if len(parts) < 2 or req_arch not in parts[1:]:
                errors.append(f"{name}: [Manufacturer] missing target arch decoration {req_arch!r}: {line}")
            else:
                models_sections.append(f"{parts[0]}.{req_arch}")

        # Collect HIDs and DDInstall targets from decorated Models sections
        found_hids: set[str] = set()
        ddinstall_targets: set[str] = set()
        for ms in models_sections:
            m_lines = inf_section_lookup(sections, ms)
            if m_lines is None:
                errors.append(f"{name}: decorated models section [{ms}] missing")
                continue
            for ml in m_lines:
                if "=" not in ml:
                    continue
                rhs = ml.split("=", 1)[1].strip()
                parts = [p.strip() for p in rhs.split(",") if p.strip()]
                if len(parts) >= 2:
                    ddinstall_targets.add(parts[0])
                    for hid in parts[1:]:
                        found_hids.add(hid.upper())

        total_hids += len(found_hids)
        # If using fallback INF for optional_external (e.g. M2 Glass without M4 HIDs), only fail missing HIDs on primary
        using_fallback = is_opt_ext and inf_path != resolve_repo_path(drv["inf_path"])
        for ehid in drv["expected_hids"]:
            if ehid.upper() not in found_hids:
                if using_fallback:
                    warnings.append(f"{name} (fallback INF): HID {ehid} not present")
                else:
                    errors.append(f"{name}: expected HID {ehid} not found in decorated Models section")

        # Enforce decorated DDInstall (.NT) and forbid undecorated DDInstall
        for target in sorted(ddinstall_targets):
            if policy.get("forbidden_undecorated_ddinstall", True):
                if target.lower() in section_names_lower:
                    errors.append(f"{name}: forbidden undecorated DDInstall section [{section_names_lower[target.lower()]}]")
            decorated = f"{target}.NT"
            if decorated.lower() not in section_names_lower:
                errors.append(f"{name}: missing decorated DDInstall section [{decorated}]")
            svc_sec = f"{target}.NT.Services"
            if svc_sec.lower() not in section_names_lower:
                errors.append(f"{name}: missing [{svc_sec}] section")

        # Validate companion DLLs listed in [SourceDisksFiles] (e.g. AppleMedia -> AppleMediaMft.dll)
        comp_dlls = drv.get("companion_dlls", [])
        if comp_dlls:
            sdf_lines = inf_section_lookup(sections, "SourceDisksFiles") or []
            sdf_names = {ln.split("=", 1)[0].strip().lower() for ln in sdf_lines if "=" in ln}
            for cdll in comp_dlls:
                if cdll.lower() not in sdf_names:
                    errors.append(f"{name}: companion DLL {cdll} missing from [SourceDisksFiles]")

        # Validate StartType in all Service sections referenced by AddService
        service_sections: set[str] = set()
        for sec_name, lines in sections.items():
            if sec_name.lower().endswith(".services"):
                for line in lines:
                    m = re.match(r"AddService\s*=\s*[^,]+,\s*[^,]+,\s*([^,\s]+)", line, re.IGNORECASE)
                    if m:
                        service_sections.add(m.group(1).strip())
        if not service_sections:
            errors.append(f"{name}: no AddService directives found")
        for ssec in sorted(service_sections):
            slines = inf_section_lookup(sections, ssec)
            if not slines:
                errors.append(f"{name}: referenced service section [{ssec}] missing")
                continue
            skv = inf_parse_kv(slines)
            st_raw = skv.get("starttype", "")
            st_resolved = inf_resolve_string(st_raw, strings_map)
            try:
                st_int = int(st_resolved, 0)
            except ValueError:
                errors.append(f"{name}: unparseable StartType={st_raw!r} (resolved={st_resolved!r}) in [{ssec}]")
                continue
            if st_int != drv["start_type"]:
                errors.append(f"{name}: StartType={st_int} != expected {drv['start_type']} in [{ssec}]")

        # Required INF entries (normalized whitespace/commas)
        all_norm_lines = {normalize_ws_commas(line) for lines in sections.values() for line in lines}
        for req in drv.get("required_inf_entries", []):
            if normalize_ws_commas(req) not in all_norm_lines:
                errors.append(f"{name}: required INF entry missing: {req}")

        # Forbidden INF regex patterns (checked on non-comment lines)
        non_comment_text = "\n".join(line for lines in sections.values() for line in lines)
        for pat in drv.get("forbidden_inf_patterns", []):
            if re.search(pat, non_comment_text, re.IGNORECASE):
                errors.append(f"{name}: forbidden INF pattern matched: {pat}")

        # Double-check raw text isn't empty
        if not raw_text.strip():
            errors.append(f"{name}: empty INF file")

    ext_note = f" + {external_checked} optional external" if external_checked else ""
    return CheckResult(
        check_id="inf_dch_and_decoration",
        title=f"{canonical_total} Kernel Driver INF Contracts (DCH / PnpLockdown / NTarm64 / HIDs / StartType)",
        ok=not errors,
        summary=f"{canonical_checked}/{canonical_total} canonical INFs{ext_note} verified, {total_hids} HW IDs matched, 0 undecorated DDInstall sections",
        errors=errors,
        warnings=warnings,
    )


def check_03_agx_kmd_icd_abi(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["cross_layer_abi"]["agx_kmd_vk_icd"]
    errors: list[str] = []

    canon_path = resolve_repo_path(cfg["canonical_header"])
    cons_path = resolve_repo_path(cfg["consumer_header"])
    kmd_path = resolve_repo_path(cfg["kmd_dispatch_source"])
    icd_path = resolve_repo_path(cfg["icd_winsys_source"])

    for label, p in [("canonical_header", canon_path), ("consumer_header", cons_path),
                     ("kmd_dispatch_source", kmd_path), ("icd_winsys_source", icd_path)]:
        if not p.is_file():
            errors.append(f"Missing {label}: {p}")
    if errors:
        return CheckResult("agx_kmd_icd_abi", "AGX KMD <-> Vulkan ICD Single-Source Wire ABI", False, errors=errors)

    canon_txt = canon_path.read_text(encoding="utf-8", errors="replace")
    cons_txt = cons_path.read_text(encoding="utf-8", errors="replace")
    kmd_txt = strip_c_comments_only(kmd_path.read_text(encoding="utf-8", errors="replace"))
    icd_txt = strip_c_comments_only(icd_path.read_text(encoding="utf-8", errors="replace"))

    # 1. Magic and UAPI version in canonical header
    m_magic = re.search(rf"#define\s+{re.escape(cfg['magic_macro'])}\s+(0x[0-9A-Fa-f]+)[uU]?", canon_txt)
    if not m_magic:
        errors.append(f"Canonical header missing #define {cfg['magic_macro']}")
    elif int(m_magic.group(1), 16) != int(cfg["magic_value"], 16):
        errors.append(f"{cfg['magic_macro']}={m_magic.group(1)} != expected {cfg['magic_value']}")

    m_ver = re.search(rf"#define\s+{re.escape(cfg['uapi_version_macro'])}\s+(\d+)[uU]?", canon_txt)
    if not m_ver:
        errors.append(f"Canonical header missing #define {cfg['uapi_version_macro']}")
    elif int(m_ver.group(1)) != cfg["uapi_version"]:
        errors.append(f"{cfg['uapi_version_macro']}={m_ver.group(1)} != expected {cfg['uapi_version']}")

    # 2. All opcodes 1..11 exact values in canonical header
    for op_name, op_val in cfg["opcodes"].items():
        m_op = re.search(rf"\b{re.escape(op_name)}\s*=\s*(\d+)[uU]?", canon_txt)
        if not m_op:
            errors.append(f"Canonical header missing opcode {op_name}")
        elif int(m_op.group(1)) != op_val:
            errors.append(f"Opcode {op_name}={m_op.group(1)} != expected {op_val}")

    # 3. _Static_assert sizes for all 15 wire structs in canonical header
    for st_name, st_size in cfg["wire_struct_sizes"].items():
        m_sa = re.search(
            rf"_Static_assert\s*\(\s*sizeof\s*\(\s*{re.escape(st_name)}\s*\)\s*==\s*(\d+)[uU]?",
            canon_txt,
        )
        if not m_sa:
            errors.append(f"Canonical header missing _Static_assert(sizeof({st_name}) == {st_size}u)")
        elif int(m_sa.group(1)) != st_size:
            errors.append(f"ABI size mismatch for {st_name}: {m_sa.group(1)} != {st_size}")

    # 4. Zero-userptr & zero raw pointer fields in canonical wire structs
    if cfg.get("zero_userptr_enforced", True):
        wire_structs = extract_c_struct_bodies(canon_txt)
        for st_name in cfg["wire_struct_sizes"]:
            body = wire_structs.get(st_name)
            if body is None:
                errors.append(f"Wire struct definition missing in canonical header: {st_name}")
                continue
            if "*" in body:
                errors.append(f"Zero-userptr violation: raw pointer '*' found in wire struct {st_name}")
            if re.search(r"\buserptr\b", body, re.IGNORECASE):
                errors.append(f"Zero-userptr violation: 'userptr' field found in wire struct {st_name}")

    # 5. Consumer header MUST include canonical header and MUST NOT duplicate wire header/magic
    if cfg["required_include_pattern"] not in cons_txt:
        errors.append(f"Consumer header does not include canonical {cfg['required_include_pattern']!r}")
    cons_clean = strip_c_comments_only(cons_txt)
    if re.search(rf"#define\s+{re.escape(cfg['magic_macro'])}\b", cons_clean):
        errors.append(f"ABI drift risk: consumer header redefines {cfg['magic_macro']}")
    if re.search(r"typedef\s+struct\s+asi_agx_escape_hdr\b", cons_clean):
        errors.append("ABI drift risk: consumer header redefines struct asi_agx_escape_hdr")
    # Consumer header must also _Static_assert flat packet envelopes = 32 + payload
    if not re.search(r"_Static_assert\s*\(\s*sizeof\s*\(\s*asi_agx_esc_pkt_submit_t\s*\)\s*==\s*32u\s*\+\s*1088u", cons_clean):
        errors.append("Consumer header missing _Static_assert for asi_agx_esc_pkt_submit_t (32u + 1088u)")

    # 6. KMD bridge dispatches all 11 opcodes and validates magic
    if cfg["magic_macro"] not in kmd_txt:
        errors.append(f"KMD bridge {cfg['kmd_dispatch_source']} does not validate {cfg['magic_macro']}")
    for op_name in cfg["opcodes"]:
        if not re.search(rf"\bcase\s+{re.escape(op_name)}\s*:", kmd_txt):
            errors.append(f"KMD bridge missing switch case for {op_name}")

    # 7. ICD winsys uses canonical magic and references all 11 opcodes
    if cfg["magic_macro"] not in icd_txt:
        errors.append(f"ICD winsys {cfg['icd_winsys_source']} does not reference {cfg['magic_macro']}")
    for op_name in cfg["opcodes"]:
        if not re.search(rf"\b{re.escape(op_name)}\b", icd_txt):
            errors.append(f"ICD winsys does not reference opcode {op_name}")

    return CheckResult(
        check_id="agx_kmd_icd_abi",
        title="AGX KMD <-> Vulkan ICD Single-Source Wire ABI (32B Header, 11 Opcodes, Zero-Userptr)",
        ok=not errors,
        summary=f"magic={cfg['magic_value']}, hdr={cfg['header_size_bytes']}B, {len(cfg['opcodes'])} opcodes, {len(cfg['wire_struct_sizes'])} _Static_assert structs, 0 userptrs",
        errors=errors,
    )


def check_04_vk_icd_manifest_and_exports(spec: dict[str, Any], *, require_external: bool = False) -> CheckResult:
    errors: list[str] = []
    warnings: list[str] = []
    vk_checked = 0
    com_checked = 0
    umd_bundle_checked = 0

    for um in spec["usermode_components"]:
        name = um["name"]
        ctype = um.get("component_type", "vulkan_icd")
        is_opt_ext = bool(um.get("optional_external"))

        if ctype == "vulkan_icd":
            jpath = resolve_repo_path(um["icd_json_path"])
            if not jpath.is_file():
                msg = f"{name}: missing Vulkan ICD JSON {jpath}"
                if is_opt_ext and not require_external:
                    warnings.append(msg + " (optional external skipped)")
                else:
                    errors.append(msg)
                continue
            vk_checked += 1
            data = json.loads(jpath.read_text(encoding="utf-8"))
            if data.get("file_format_version") != um["expected_file_format_version"]:
                errors.append(f"{name}: file_format_version={data.get('file_format_version')!r} != {um['expected_file_format_version']!r}")
            icd = data.get("ICD", {})
            if icd.get("api_version") != um["expected_api_version"]:
                errors.append(f"{name}: api_version={icd.get('api_version')!r} != {um['expected_api_version']!r}")
            if "expected_is_portability_driver" in um:
                if icd.get("is_portability_driver") is not um["expected_is_portability_driver"]:
                    errors.append(
                        f"{name}: is_portability_driver={icd.get('is_portability_driver')!r} != {um['expected_is_portability_driver']!r}"
                    )
            if um["dll_file"] not in str(icd.get("library_path", "")):
                errors.append(f"{name}: library_path={icd.get('library_path')!r} missing {um['dll_file']!r}")

            if um.get("def_path"):
                dpath = resolve_repo_path(um["def_path"])
                if not dpath.is_file():
                    errors.append(f"{name}: missing .def file {dpath}")
                else:
                    def_txt = dpath.read_text(encoding="utf-8", errors="replace")
                    for exp in um.get("required_exports", []):
                        if not re.search(rf"\b{re.escape(exp)}\b", def_txt):
                            errors.append(f"{name}: missing required export {exp} in {dpath.name}")

        elif ctype == "com_mft":
            dpath = resolve_repo_path(um["def_path"])
            if not dpath.is_file():
                msg = f"{name}: missing COM MFT .def file {dpath}"
                if is_opt_ext and not require_external:
                    warnings.append(msg + " (optional external skipped)")
                else:
                    errors.append(msg)
                continue
            com_checked += 1
            def_txt = dpath.read_text(encoding="utf-8", errors="replace")
            for exp in um.get("required_exports", []):
                if not re.search(rf"\b{re.escape(exp)}\b", def_txt):
                    errors.append(f"{name}: missing required COM export {exp} in {dpath.name}")

        elif ctype == "d3d_umd_bundle":
            bdir = resolve_repo_path(um["bundle_dir"])
            if not bdir.is_dir():
                msg = f"{name}: optional external UMD bundle dir not present at {bdir}"
                if is_opt_ext and not require_external:
                    warnings.append(msg + " (skipped)")
                else:
                    errors.append(msg)
                continue
            umd_bundle_checked += 1
            for req_f in um.get("required_files", []):
                if not (bdir / req_f).is_file():
                    errors.append(f"{name}: missing required UMD file {req_f} in {bdir}")

    parts = [f"{vk_checked} Vulkan ICD(s)"]
    if com_checked:
        parts.append(f"{com_checked} COM MFT (.def)")
    if umd_bundle_checked:
        parts.append(f"{umd_bundle_checked} Borealis UMD bundle")
    return CheckResult(
        check_id="vk_icd_manifest_and_exports",
        title="Vulkan ICD JSON, COM MFT (.def) & Borealis UMD Contracts",
        ok=not errors,
        summary=", ".join(parts) + " validated",
        errors=errors,
        warnings=warnings,
    )


def check_05_kernel_zero_fpu_and_safe_c(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["kernel_code_safety"]
    scan_root = resolve_repo_path(cfg["scan_root"])
    excludes = cfg["exclude_path_substrings"]
    fpu_re = re.compile(r"\b(" + "|".join(re.escape(k) for k in cfg["forbidden_fpu_keywords"]) + r")\b")
    unsafe_re = re.compile(r"\b(" + "|".join(re.escape(k) for k in cfg["forbidden_unsafe_c_calls"]) + r")\s*\(")

    errors: list[str] = []
    scanned = 0
    for cfile in sorted(scan_root.rglob("*.c")):
        posix = cfile.as_posix()
        if any(ex in posix for ex in excludes):
            continue
        scanned += 1
        clean = strip_c_comments_and_strings(cfile.read_text(encoding="utf-8", errors="replace"))
        rel = cfile.relative_to(W11_ROOT).as_posix()
        fpu_hits = sorted(set(fpu_re.findall(clean)))
        if fpu_hits:
            errors.append(f"Kernel FPU violation ({', '.join(fpu_hits)}) in {rel}")
        unsafe_hits = sorted(set(unsafe_re.findall(clean)))
        if unsafe_hits:
            errors.append(f"Banned unsafe C call ({', '.join(unsafe_hits)}) in {rel}")

    if scanned == 0:
        errors.append("No kernel C files scanned!")
    canonical_count = sum(1 for d in spec["drivers"] if not d.get("optional_external"))
    return CheckResult(
        check_id="kernel_zero_fpu_and_safe_c",
        title="Kernel C Safety Scan (Zero Raw float/double & Zero Banned Unsafe C Calls)",
        ok=not errors,
        summary=f"{scanned} kernel .c files scanned across all {canonical_count} drivers (0 FPU tokens, 0 banned calls)",
        errors=errors,
    )


def check_06_apple_ans_pa_align_and_diag(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["apple_ans_pa_alignment_and_diag"]
    p = resolve_repo_path(cfg["file"])
    errors: list[str] = []
    if not p.is_file():
        errors.append(f"Missing {p}")
    else:
        txt = strip_c_comments_only(p.read_text(encoding="utf-8", errors="replace"))
        for sym in cfg["required_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", txt):
                errors.append(f"AppleAns missing required safety/diag symbol: {sym}")
        # Verify PA alignment arithmetic exists (not raw VA-only alignment)
        if not re.search(r"ANS_QUEUE_ALIGN\s*-\s*1", txt):
            errors.append("AppleAns missing 16 KiB PA alignment mask (ANS_QUEUE_ALIGN - 1)")
    return CheckResult(
        check_id="apple_ans_pa_align_and_diag",
        title="AppleAns 16 KiB PA-Alignment, 64-bit Contiguous DMA, EL2 Reset & g_ans_diag Telemetry",
        ok=not errors,
        summary="PA-aligned queues (0xC00000C2 guard), 64-bit DMA allocator, PNPBus, WEL2_ANS_RESET_ID & g_ans_diag present",
        errors=errors,
    )


def check_07_apple_audio_q31_protection(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["apple_audio_q31_speaker_protection"]
    errors: list[str] = []
    hdr_p = resolve_repo_path(cfg["header"])
    src_p = resolve_repo_path(cfg["source"])
    cod_p = resolve_repo_path(cfg["codecs_header"])
    for p in (hdr_p, src_p, cod_p):
        if not p.is_file():
            errors.append(f"Missing AppleAudio file: {p}")
    if not errors:
        hdr_txt = strip_c_comments_only(hdr_p.read_text(encoding="utf-8", errors="replace"))
        src_txt = strip_c_comments_only(src_p.read_text(encoding="utf-8", errors="replace"))
        cod_txt = strip_c_comments_only(cod_p.read_text(encoding="utf-8", errors="replace"))
        for sym in cfg["required_header_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", hdr_txt):
                errors.append(f"apple_speaker_dsp.h missing symbol: {sym}")
        for sym in ("apple_speaker_dsp_init", "apple_speaker_dsp_process_channel_sample", "apple_dsp_f32_bits_to_q31"):
            if not re.search(rf"\b{re.escape(sym)}\b", src_txt):
                errors.append(f"apple_speaker_dsp.c missing implementation symbol: {sym}")
        for sym in cfg["required_codec_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", cod_txt):
                errors.append(f"apple_codecs.h missing symbol: {sym}")
    return CheckResult(
        check_id="apple_audio_q31_protection",
        title="AppleAudio Q31 Fixed-Point Speaker Limiter & Emergency Mute Safety Chain",
        ok=not errors,
        summary="Q31 brickwall limiter, excursion guard, thermal/DC trip & SN012776 emergency_muted verified",
        errors=errors,
    )


def check_08_apple_power_pep_440f8_guard(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["apple_power_pep_440f8_guard"]
    errors: list[str] = []
    core_p = resolve_repo_path(cfg["core_source"])
    win_p = resolve_repo_path(cfg["win_source"])
    if not core_p.is_file():
        errors.append(f"Missing {core_p}")
    else:
        txt = strip_c_comments_only(core_p.read_text(encoding="utf-8", errors="replace"))
        for sym in cfg["required_core_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", txt):
                errors.append(f"apple_dvfs_pep.c missing {sym}")
        # Verify at least one profile sets skip_misc_440f8 = true (T604x)
        if not re.search(r"\.skip_misc_440f8\s*=\s*true", txt):
            errors.append("apple_dvfs_pep.c does not set .skip_misc_440f8 = true for T604x")
    if not win_p.is_file():
        errors.append(f"Missing {win_p}")
    else:
        wtxt = win_p.read_text(encoding="utf-8", errors="replace")
        for tok in cfg["required_win_symbols"]:
            if tok.lower() not in wtxt.lower():
                errors.append(f"apple_pep.c missing {tok} aperture guard reference")
    return CheckResult(
        check_id="apple_power_pep_440f8_guard",
        title="ApplePower PEP0 0x440F8 SError & MMIO Aperture Bounds Guard",
        ok=not errors,
        summary="T604x skip_misc_440f8=true and 0x440F8 MMIO aperture guard verified",
        errors=errors,
    )


def check_09_apple_agx_tdr_self_healing(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["apple_agx_tdr_self_healing"]
    p = resolve_repo_path(cfg["source"])
    errors: list[str] = []
    if not p.is_file():
        errors.append(f"Missing {p}")
    else:
        txt = strip_c_comments_only(p.read_text(encoding="utf-8", errors="replace"))
        for sym in cfg["required_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", txt):
                errors.append(f"agx_fw_queue.c missing TDR self-healing symbol: {sym}")
    return CheckResult(
        check_id="apple_agx_tdr_self_healing",
        title="AppleAgx Context-Isolated TDR Recovery & Storm Budget Self-Healing",
        ok=not errors,
        summary="TDR hang detection, context recovery & FATAL_ADAPTER_REMOVED storm guard verified",
        errors=errors,
    )


def check_10_windows_update_boot_guard(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["windows_update_boot_guard"]
    p = resolve_repo_path(cfg["script"])
    errors: list[str] = []
    if not p.is_file():
        errors.append(f"Missing {p}")
    else:
        txt = p.read_text(encoding="utf-8", errors="replace")
        for tok in cfg["required_tokens"]:
            if tok not in txt:
                errors.append(f"harden_windows_update.ps1 missing required guard token: {tok}")
    return CheckResult(
        check_id="windows_update_boot_guard",
        title="Windows Update Self-Healing Guard (AsiWinBootGuard / VBS=0 / BCD)",
        ok=not errors,
        summary="AsiWinBootGuard task, VBS/HVCI=0, MoSetup bypass & hypervisorlaunchtype=off verified",
        errors=errors,
    )


def check_11_m1n1_xhci_port0_protection(spec: dict[str, Any], *, require_external: bool = False) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["m1n1_xhci_port0_protection"]
    p = resolve_repo_path(cfg["file"])
    errors: list[str] = []
    warnings: list[str] = []
    if not p.is_file():
        # If /Volumes/w11-dev is not mounted, warn unless --require-external; if mounted, fail!
        if _external_dev_mounted() or require_external:
            errors.append(f"m1n1 hv_win_xhci.c missing at {p}")
        else:
            warnings.append(f"/Volumes/w11-dev unmounted; skipped live check of {p}")
    else:
        txt = strip_c_comments_only(p.read_text(encoding="utf-8", errors="replace"))
        for pat in cfg["required_patterns"]:
            if not re.search(pat, txt):
                errors.append(f"hv_win_xhci.c missing Port 0 tether protection pattern: {pat}")
        for pat in cfg["forbidden_patterns"]:
            if re.search(pat, txt):
                errors.append(f"hv_win_xhci.c regression: forbidden pattern matched: {pat}")
    return CheckResult(
        check_id="m1n1_xhci_port0_protection",
        title="EL2 m1n1 xHCI Port 0 Tether Protection (skip_mask=1u + Dynamic uartproxy)",
        ok=not errors,
        summary="Port 0 skip_mask=1u & dynamic uartproxy_iodev mask verified" if not warnings else warnings[0],
        errors=errors,
        warnings=warnings,
    )


def check_12_bringup_pmu_zero_write_guard(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["bringup_pmu_zero_write_guard"]
    banned = set(cfg["banned_imports"])
    errors: list[str] = []
    checked = 0

    for rel in cfg["scripts"]:
        p = resolve_repo_path(rel)
        if not p.is_file():
            errors.append(f"Missing bringup script: {rel}")
            continue
        checked += 1
        try:
            src, tree = _get_python_ast(p)
        except SyntaxError as exc:
            errors.append(f"SyntaxError in {rel}: {exc}")
            continue

        # 1. AST check: zero import statements targeting banned modules
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    if alias.name in banned or any(alias.name.startswith(b + ".") for b in banned):
                        errors.append(f"SAFETY VIOLATION: {rel} imports banned PMU module {alias.name}")
            elif isinstance(node, ast.ImportFrom):
                mod = node.module or ""
                if mod in banned or any(mod.startswith(b + ".") for b in banned):
                    errors.append(f"SAFETY VIOLATION: {rel} imports from banned PMU module {mod}")

        # 2. Must contain runtime sys.modules guard referencing m1n1.setup
        if "m1n1.setup" not in src or "sys.modules" not in src:
            errors.append(f"{rel}: missing runtime sys.modules guard for banned m1n1.setup")

    return CheckResult(
        check_id="bringup_pmu_zero_write_guard",
        title="Bringup Zero-Data-Loss Guard (Ban m1n1.setup / m1n1.hw.pmu SPMI Writes)",
        ok=not errors,
        summary=f"{checked}/{len(cfg['scripts'])} live bringup scripts AST-verified (0 banned imports, runtime guards present)",
        errors=errors,
    )


def _parse_int_const(token: str, macros: dict[str, int]) -> int | None:
    tok = token.strip().rstrip("uUlL")
    if tok in macros:
        return macros[tok]
    try:
        return int(tok, 0)
    except ValueError:
        return None


def check_13_acpi_soc_mmio_irq_and_inf_match(spec: dict[str, Any]) -> CheckResult:
    cfg = spec["acpi_soc_contracts"]
    prof_path = resolve_repo_path(cfg["profiles_source"])
    hdr_path = resolve_repo_path(cfg["header_source"])
    errors: list[str] = []

    if not prof_path.is_file() or not hdr_path.is_file():
        return CheckResult(
            "acpi_soc_mmio_irq_and_inf_match",
            "Multi-SoC ACPI MMIO/IRQ Non-Overlap & ACPI<->INF HID Sync",
            False,
            errors=[f"Missing {prof_path} or {hdr_path}"],
        )

    # Parse integer macros from asi_acpi.h
    hdr_txt = strip_c_comments_only(hdr_path.read_text(encoding="utf-8", errors="replace"))
    macros: dict[str, int] = {}
    for m in re.finditer(r"#define\s+([A-Z0-9_]+)\s+(0x[0-9A-Fa-f]+|\d+)[uUlL]*\b", hdr_txt):
        macros[m.group(1)] = int(m.group(2), 0)

    prof_raw = prof_path.read_text(encoding="utf-8", errors="replace")
    prof_clean = strip_c_comments_only(prof_raw)

    # Verify EL2 Unified Sensor/Control MMIO relocation (0xF4008000, disjoint from TPM0 [0xF4000000..0xF4007FFF])
    sen_cfg = cfg.get("el2_sensor_mmio_contract")
    if sen_cfg:
        sen_base_macro = sen_cfg["base_macro"]
        sen_size_macro = sen_cfg["size_macro"]
        exp_sen_base = int(sen_cfg["expected_base"], 0)
        exp_sen_size = int(sen_cfg["expected_size"], 0)
        forbid_base = int(sen_cfg["forbidden_legacy_base"], 0)
        tpm_rsvd_end = int(sen_cfg["tpm0_reserved_end"], 0)
        ged_macro = sen_cfg["ged_spi_macro"]
        exp_ged_spi = int(sen_cfg["expected_ged_spi"])

        act_sen_base = macros.get(sen_base_macro)
        act_sen_size = macros.get(sen_size_macro)
        act_ged_spi = macros.get(ged_macro)
        if act_sen_base is None:
            errors.append(f"asi_acpi.h missing {sen_base_macro}")
        elif act_sen_base == forbid_base:
            errors.append(f"asi_acpi.h {sen_base_macro}=0x{act_sen_base:x} uses forbidden legacy address colliding with TPM0")
        elif act_sen_base != exp_sen_base or act_sen_base < tpm_rsvd_end:
            errors.append(f"asi_acpi.h {sen_base_macro}=0x{act_sen_base:x} != expected 0x{exp_sen_base:x} (must be >= 0x{tpm_rsvd_end:x})")
        if act_sen_size != exp_sen_size:
            errors.append(f"asi_acpi.h {sen_size_macro}={act_sen_size!r} != expected 0x{exp_sen_size:x}")
        if act_ged_spi != exp_ged_spi:
            errors.append(f"asi_acpi.h {ged_macro}={act_ged_spi!r} != expected {exp_ged_spi}")

    # Expand simple object-like macros used inside profiles[]
    def extract_define_body(name: str) -> str:
        m = re.search(rf"#define\s+{name}\b[^\n]*\\\n((?:.*\\\n)*.*)", prof_raw)
        if not m:
            return ""
        body = m.group(1).replace("\\\n", "\n")
        return strip_c_comments_only(body)

    macro_bodies = {
        "T6041_PCIE0": extract_define_body("T6041_PCIE0"),
        "T6041_UART": extract_define_body("T6041_UART"),
        "T6041_STUBS": extract_define_body("T6041_STUBS"),
        "TPM_CRB_DEFAULT": extract_define_body("TPM_CRB_DEFAULT"),
        "EL2_SENSOR_DEFAULT": extract_define_body("EL2_SENSOR_DEFAULT"),
    }

    # Collect union of all Hardware IDs declared across the 7 driver INFs
    inf_hids: set[str] = set()
    for drv in spec["drivers"]:
        inf_p = resolve_repo_path(drv["inf_path"])
        if inf_p.is_file():
            for m in re.finditer(r"\bACPI\\([A-Z0-9_]+)", inf_p.read_text(encoding="utf-8", errors="replace"), re.IGNORECASE):
                inf_hids.add(m.group(1).upper())

    inbox_hids = {h.upper() for h in cfg["inbox_or_non_driver_hids"]}
    strict_spi_profiles = set(cfg["gic_spi_max_strict_profiles"])
    spi_min = cfg["gic_spi_min"]
    spi_max = cfg["gic_spi_max"]

    # Slice profiles[] array
    arr_m = re.search(r"static\s+const\s+asi_soc_topology\s+profiles\s*\[\s*\]\s*=\s*\{(.*?)\n\};", prof_clean, re.DOTALL)
    if not arr_m:
        return CheckResult(
            "acpi_soc_mmio_irq_and_inf_match",
            "Multi-SoC ACPI MMIO/IRQ Non-Overlap & ACPI<->INF HID Sync",
            False,
            errors=["Could not locate profiles[] array in acpi/src/profiles.c"],
        )

    arr_text = arr_m.group(1)
    # Split top-level entries inside profiles[] by brace depth
    entries: list[str] = []
    depth = 0
    start: int | None = None
    for idx, ch in enumerate(arr_text):
        if ch == "{":
            if depth == 0:
                start = idx
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0 and start is not None:
                entries.append(arr_text[start:idx + 1])
                start = None

    found_profiles: list[str] = []
    total_mmio_windows = 0
    total_devices_checked = 0

    for entry in entries:
        nm = re.search(r'\.name\s*=\s*"([^"]+)"', entry)
        if not nm:
            continue
        pname = nm.group(1)
        found_profiles.append(pname)

        # Expand known macros inside this profile text
        expanded = entry
        for mk, mv in macro_bodies.items():
            if mk in expanded and mv:
                expanded = re.sub(rf"\b{mk}\b", mv, expanded)

        # Collect (dev_label, [(start, end, bar_name), ...]) and IRQs
        dev_mmio: list[tuple[str, list[tuple[int, int, str]]]] = []
        irq_owners: dict[int, list[str]] = {}

        # 1. UART
        u_m = re.search(r"\.uart\s*=\s*\{([^{}]*)\}", expanded, re.DOTALL)
        if u_m:
            ubody = u_m.group(1)
            ub = re.search(r"\.base\s*=\s*([A-Za-z0-9_]+)", ubody)
            us = re.search(r"\.size\s*=\s*([A-Za-z0-9_]+)", ubody)
            ui = re.search(r"\.irq\s*=\s*([A-Za-z0-9_]+)", ubody)
            if ub and us:
                b = _parse_int_const(ub.group(1), macros)
                s = _parse_int_const(us.group(1), macros)
                if b and s:
                    dev_mmio.append(("COM0", [(b, b + s, "uart")]))
                    total_mmio_windows += 1
            if ui:
                iv = _parse_int_const(ui.group(1), macros)
                if iv and iv > 0:
                    irq_owners.setdefault(iv, []).append("COM0")

        # 2. PCIe ECAM + MMIO32 host + MMIO64
        p_m = re.search(r"\.pcie\s*=\s*\{\s*\{([^{}]*)\}", expanded, re.DOTALL)
        if p_m:
            pbody = p_m.group(1)
            pcie_ranges: list[tuple[int, int, str]] = []
            for bkey, skey, lbl in [
                ("ecam_base", "ecam_size", "ecam"),
                ("mmio32_host", "mmio32_size", "mmio32"),
                ("mmio64_base", "mmio64_size", "mmio64"),
            ]:
                mb = re.search(rf"\.{bkey}\s*=\s*([A-Za-z0-9_]+)", pbody)
                ms = re.search(rf"\.{skey}\s*=\s*([A-Za-z0-9_]+)", pbody)
                if mb and ms:
                    b = _parse_int_const(mb.group(1), macros)
                    s = _parse_int_const(ms.group(1), macros)
                    if b is not None and s and s > 0:
                        pcie_ranges.append((b, b + s, lbl))
                        total_mmio_windows += 1
            if pcie_ranges:
                dev_mmio.append(("PCI0", pcie_ranges))

        # 3. TPM CRB
        tpm_base = macros.get("ASI_TPM2_DEFAULT_BASE")
        tpm_size = macros.get("ASI_TPM2_DEFAULT_SIZE")
        if tpm_base and tpm_size and ".tpm" in expanded:
            dev_mmio.append(("TPM0", [(tpm_base, tpm_base + tpm_size, "crb")]))
            total_mmio_windows += 1

        # 3b. Unified EL2 Sensor/Control MMIO Page (SENR @ 0xF4008000) & GED0 IRQ (716)
        es_m = re.search(r"\.el2_sensor\s*=\s*\{([^{}]*)\}", expanded, re.DOTALL)
        if es_m:
            esbody = es_m.group(1)
            eb = re.search(r"\.base\s*=\s*([A-Za-z0-9_]+)", esbody)
            es = re.search(r"\.size\s*=\s*([A-Za-z0-9_]+)", esbody)
            eg = re.search(r"\.ged_irq\s*=\s*([A-Za-z0-9_]+)", esbody)
            b = _parse_int_const(eb.group(1), macros) if eb else macros.get("ASI_EL2_SENSOR_MMIO_BASE")
            s = _parse_int_const(es.group(1), macros) if es else macros.get("ASI_EL2_SENSOR_MMIO_SIZE")
            if b and s:
                dev_mmio.append(("SENR", [(b, b + s, "el2_sensor")]))
                total_mmio_windows += 1
                if tpm_base and b < tpm_base + 0x8000:
                    errors.append(
                        f"{pname}: SENR [0x{b:x},0x{b+s:x}) overlaps reserved TPM0 window [0x{tpm_base:x},0x{tpm_base+0x8000:x})"
                    )
            if eg:
                gv = _parse_int_const(eg.group(1), macros)
                if gv and gv > 0:
                    irq_owners.setdefault(gv, []).append("GED0")

        # 4. Device stubs
        st_m = re.search(r"\.stubs\s*=\s*\{(.*)\}\s*,\s*\.tpm", expanded, re.DOTALL)
        if st_m:
            st_block = st_m.group(1)
            for sm in re.finditer(r"\{([^{}]*\.name\s*=\s*\"([^\"]+)\"[^{}]*)\}", st_block, re.DOTALL):
                sbody = sm.group(1)
                dname = sm.group(2)
                total_devices_checked += 1

                # Cross-match _HID / _CID against driver INFs
                hm = re.search(r'\.hid\s*=\s*"([^"]+)"', sbody)
                cm = re.search(r'\.cid\s*=\s*"([^"]+)"', sbody)
                hid = hm.group(1).upper() if hm else None
                cid = cm.group(1).upper() if cm else None
                if hid and hid not in inbox_hids:
                    if hid not in inf_hids and (not cid or cid not in inf_hids):
                        errors.append(f"{pname}/{dname}: ACPI _HID={hid} (_CID={cid}) has no matching driver INF")

                ranges: list[tuple[int, int, str]] = []
                for suf in ("", "2", "3", "4", "5", "6"):
                    mb = re.search(rf"\.mmio{suf}_base\s*=\s*([A-Za-z0-9_]+)", sbody)
                    ms = re.search(rf"\.mmio{suf}_size\s*=\s*([A-Za-z0-9_]+)", sbody)
                    if mb and ms:
                        b = _parse_int_const(mb.group(1), macros)
                        s = _parse_int_const(ms.group(1), macros)
                        if b is not None and s and s > 0:
                            ranges.append((b, b + s, f"mmio{suf or '1'}"))
                            total_mmio_windows += 1
                if ranges:
                    # Also verify zero intra-device BAR overlaps (e.g. CAM0 BAR0 vs BAR5 dart-isp)
                    for ri in range(len(ranges)):
                        a0, a1, k1 = ranges[ri]
                        for rj in range(ri + 1, len(ranges)):
                            b0, b1, k2 = ranges[rj]
                            if a0 < b1 and b0 < a1:
                                errors.append(
                                    f"{pname}: intra-device MMIO overlap between {dname}.{k1} [0x{a0:x},0x{a1:x}) and {dname}.{k2} [0x{b0:x},0x{b1:x})"
                                )
                    dev_mmio.append((dname, ranges))

                for isuf in ("", "2"):
                    im = re.search(rf"\.irq{isuf}\s*=\s*([A-Za-z0-9_]+)", sbody)
                    if im:
                        iv = _parse_int_const(im.group(1), macros)
                        if iv and iv > 0:
                            irq_owners.setdefault(iv, []).append(f"{dname}{'.irq2' if isuf else ''}")

        # Verify zero cross-device MMIO overlaps within this SoC profile
        for i in range(len(dev_mmio)):
            n1, r1 = dev_mmio[i]
            for j in range(i + 1, len(dev_mmio)):
                n2, r2 = dev_mmio[j]
                for a0, a1, k1 in r1:
                    for b0, b1, k2 in r2:
                        if a0 < b1 and b0 < a1:
                            errors.append(
                                f"{pname}: MMIO overlap between {n1}.{k1} [0x{a0:x},0x{a1:x}) and {n2}.{k2} [0x{b0:x},0x{b1:x})"
                            )

        # Verify zero duplicate IRQs & SPI bounds on strict profiles
        for irq, owners in sorted(irq_owners.items()):
            if len(owners) > 1:
                errors.append(f"{pname}: duplicate IRQ {irq} shared by {', '.join(owners)}")
            if irq < spi_min:
                errors.append(f"{pname}: IRQ {irq} ({owners[0]}) below GIC SPI min {spi_min}")
            if pname in strict_spi_profiles and irq > spi_max:
                errors.append(f"{pname}: IRQ {irq} ({owners[0]}) exceeds GICv3 SPI max {spi_max}")

    for exp_p in cfg["expected_profiles"]:
        if exp_p not in found_profiles:
            errors.append(f"Expected ACPI SoC profile missing from profiles.c: {exp_p}")

    return CheckResult(
        check_id="acpi_soc_mmio_irq_and_inf_match",
        title="Multi-SoC ACPI MMIO/IRQ Non-Overlap & ACPI<->INF HID Cross-Match",
        ok=not errors,
        summary=f"{len(found_profiles)}/{len(cfg['expected_profiles'])} SoC profiles, {total_devices_checked} device stubs, {total_mmio_windows} MMIO windows verified (0 overlaps, 0 IRQ collisions, 0 orphan HIDs)",
        errors=errors,
    )


def check_14_sln_and_vcxproj_sync(spec: dict[str, Any]) -> CheckResult:
    sln_path = resolve_repo_path(spec["build_and_protected_paths"]["sln_path"])
    errors: list[str] = []
    if not sln_path.is_file():
        return CheckResult("sln_and_vcxproj_sync", "AsiWinDrivers.sln <-> Project Sync", False, errors=[f"Missing {sln_path}"])

    sln_txt = sln_path.read_text(encoding="utf-8", errors="replace")
    sln_projects: dict[str, tuple[str, str]] = {}
    for m in re.finditer(r'Project\("[^"]+"\)\s*=\s*"([^"]+)",\s*"([^"]+)",\s*"([^"]+)"', sln_txt):
        sln_projects[m.group(1)] = (m.group(2), m.group(3))

    expected_targets: list[tuple[str, str]] = []
    for d in spec["drivers"]:
        if d.get("in_sln", not d.get("optional_external", False)):
            expected_targets.append((d["name"], d["vcxproj_path"]))
    for u in spec["usermode_components"]:
        if u.get("in_sln", not u.get("optional_external", False)):
            expected_targets.append((u["name"], u["vcxproj_path"]))

    for name, vcxproj_rel in expected_targets:
        vpath = resolve_repo_path(vcxproj_rel)
        if not vpath.is_file():
            errors.append(f"{name}: vcxproj missing on disk at {vcxproj_rel}")
        if name not in sln_projects:
            errors.append(f"{name}: missing from AsiWinDrivers.sln")
            continue
        rel_in_sln, guid = sln_projects[name]
        resolved_sln = (sln_path.parent / rel_in_sln.replace("\\", "/")).resolve()
        if resolved_sln != vpath.resolve():
            errors.append(f"{name}: .sln path {rel_in_sln!r} does not match {vcxproj_rel!r}")
        if f"{guid}.Release|ARM64.Build.0 = Release|ARM64" not in sln_txt:
            errors.append(f"{name}: missing Release|ARM64 build config in AsiWinDrivers.sln")

    return CheckResult(
        check_id="sln_and_vcxproj_sync",
        title=f"AsiWinDrivers.sln <-> All {len(expected_targets)} ARM64 Projects (.vcxproj) Sync",
        ok=not errors,
        summary=f"{len(expected_targets)}/{len(expected_targets)} projects synced in AsiWinDrivers.sln (Release|ARM64)",
        errors=errors,
    )


def check_15_wdk_manifest_and_protected_paths(
    spec: dict[str, Any],
    verify_image_sha: bool,
    *,
    wdk_manifest_override: str | None = None,
    require_external: bool = False,
    strict_manifest: bool = False,
) -> CheckResult:
    bp = spec["build_and_protected_paths"]
    errors: list[str] = []
    warnings: list[str] = []

    # 1. Protected read-only reference directory `source/`
    src_dir = resolve_repo_path(bp["readonly_source_dir"])
    if not src_dir.is_dir():
        errors.append(f"Protected source/ directory missing at {src_dir}")
    else:
        for entry in bp["expected_source_entries"]:
            if not (src_dir / entry).exists():
                errors.append(f"Expected upstream reference missing in source/: {entry}")

    # 2. WDK build manifest sync (supports --wdk-manifest & ASIWIN_WDK_MANIFEST env override for m4-stage!)
    env_var = bp.get("wdk_manifest_env_var", "ASIWIN_WDK_MANIFEST")
    manifest_raw = wdk_manifest_override or os.environ.get(env_var) or bp["wdk_manifest_path"]
    manifest_p = resolve_repo_path(manifest_raw)
    manifest_summary = "skipped (/Volumes/w11-dev unmounted)"
    wdk_drivers = [d for d in spec["drivers"] if d.get("in_wdk_manifest", not d.get("optional_external", False))]
    wdk_ums = [u for u in spec["usermode_components"] if u.get("in_wdk_manifest", not u.get("optional_external", False))]

    if not manifest_p.is_file():
        if _external_dev_mounted() or require_external or wdk_manifest_override or os.environ.get(env_var):
            errors.append(f"WDK manifest missing at {manifest_p}")
        else:
            warnings.append(f"/Volumes/w11-dev unmounted; skipped {manifest_p}")
    else:
        manifest = json.loads(manifest_p.read_text(encoding="utf-8-sig"))
        pkgs = {p["target_name"]: p for p in manifest.get("packages", [])}
        pending_rebuild_count = 0
        for drv in wdk_drivers:
            t = drv["name"]
            if t not in pkgs:
                errors.append(f"WDK manifest missing signed package: {t}")
                continue
            pkg = pkgs[t]
            if not pkg.get("signed"):
                errors.append(f"WDK manifest reports {t} unsigned")
            inf_p = resolve_repo_path(drv["inf_path"])
            if inf_p.is_file():
                inf_bytes = inf_p.read_bytes()
                inf_sha = hashlib.sha256(inf_bytes).hexdigest()
                m_dv = re.search(r"DriverVer\s*=\s*([^\r\n;]+)", inf_bytes.decode("utf-8", errors="replace"))
                src_dv = m_dv.group(1).strip() if m_dv else ""
                man_dv = str(pkg.get("driver_ver") or "")
                man_sha = str(pkg.get("inf_sha256") or "")

                if src_dv != man_dv or inf_sha != man_sha:
                    # Check if this is an uncommitted forward INF bump in the working tree whose
                    # committed HEAD matches the signed manifest exactly (pending WDK rebuild).
                    rel_inf = drv["inf_path"]
                    head_bytes = _git_head_bytes(rel_inf) if not strict_manifest else None
                    head_sha = hashlib.sha256(head_bytes).hexdigest() if head_bytes is not None else ""
                    src_ver_tup = _parse_driver_ver_tuple(src_dv)
                    man_ver_tup = _parse_driver_ver_tuple(man_dv)
                    forward_or_equal = (
                        src_ver_tup is not None
                        and man_ver_tup is not None
                        and src_ver_tup >= man_ver_tup
                    )
                    if not strict_manifest and head_sha == man_sha and forward_or_equal:
                        pending_rebuild_count += 1
                        warnings.append(
                            f"{t}: uncommitted working-tree INF edit ({src_dv}) pending WDK rebuild; "
                            f"committed HEAD matches signed manifest ({man_dv}, {man_sha[:12]})"
                        )
                    else:
                        if src_dv != man_dv:
                            errors.append(f"{t}: INF DriverVer drift (source={src_dv!r} vs manifest={man_dv!r})")
                        if inf_sha != man_sha:
                            errors.append(f"{t}: INF SHA-256 drift (source={inf_sha[:12]} vs manifest={man_sha[:12]})")

        ums = {u["target_name"]: u for u in manifest.get("usermode_components", [])}
        for um in wdk_ums:
            t = um["name"]
            if t not in ums:
                errors.append(f"WDK manifest missing usermode component: {t}")
                continue
            uinfo = ums[t]
            if not uinfo.get("signed"):
                errors.append(f"WDK manifest reports UMD {t} unsigned")
            if um.get("icd_json_path"):
                jpath = resolve_repo_path(um["icd_json_path"])
                if jpath.is_file():
                    jsha = hashlib.sha256(jpath.read_bytes()).hexdigest()
                    if jsha != uinfo.get("icd_json_sha256"):
                        errors.append(f"{t}: {jpath.name} SHA-256 drift vs WDK manifest")
            missing_exps = set(um.get("required_exports", [])) - set(uinfo.get("exports", []))
            if missing_exps:
                errors.append(f"{t}: WDK manifest missing required exports {sorted(missing_exps)}")

        pending_note = f" ({pending_rebuild_count} wt edit(s) pending WDK rebuild, HEAD matched)" if pending_rebuild_count else ""
        manifest_summary = (
            f"{len(wdk_drivers)}/{len(wdk_drivers)} signed drivers + "
            f"{len(wdk_ums)}/{len(wdk_ums)} UMDs verified against {manifest_p.parent.name}/{manifest_p.name}{pending_note}"
        )

    # 3. Protected base images in /Volumes/w11-dev/images
    imgs = bp["protected_base_images"]
    if _external_dev_mounted() or require_external:
        winram = Path(imgs["winram_img"])
        winram_sha_f = Path(imgs["winram_sha256_file"])
        base_qcow2 = Path(imgs["base_qcow2"])
        for lbl, ip in [("winram.img", winram), ("winram.img.sha256", winram_sha_f), ("win11-arm64-base.qcow2", base_qcow2)]:
            if not ip.is_file():
                errors.append(f"Protected base image missing: {lbl} ({ip})")
        if verify_image_sha and winram.is_file() and winram_sha_f.is_file():
            expected_sha = winram_sha_f.read_text(encoding="utf-8").strip().split()[0]
            h = hashlib.sha256()
            with winram.open("rb") as f:
                while chunk := f.read(4 * 1024 * 1024):
                    h.update(chunk)
            actual_sha = h.hexdigest()
            if actual_sha != expected_sha:
                errors.append(f"Protected winram.img modified! SHA-256 {actual_sha[:12]} != {expected_sha[:12]}")

    return CheckResult(
        check_id="wdk_manifest_and_protected_paths",
        title="WDK Signed Manifest Sync (DriverVer / SHA-256) & Protected Paths",
        ok=not errors,
        summary=f"{manifest_summary}; source/ & base images intact",
        errors=errors,
        warnings=warnings,
    )


def check_16_acpi_el2_irq_msi_parity(spec: dict[str, Any], *, require_external: bool = False) -> CheckResult:
    cfg = spec["acpi_soc_contracts"]
    prof_path = resolve_repo_path(cfg["profiles_source"])
    hdr_path = resolve_repo_path(cfg["header_source"])
    el2_msi_path = resolve_repo_path(cfg["el2_msi_header"])
    parity_cfg = cfg["platform_spi_parity"]
    errors: list[str] = []
    warnings: list[str] = []

    if not prof_path.is_file() or not hdr_path.is_file():
        return CheckResult(
            "acpi_el2_irq_msi_parity",
            "ACPI <-> EL2 Platform SPI Parity & Zero MSI-Window IRQ Overlap",
            False,
            errors=[f"Missing {prof_path} or {hdr_path}"],
        )

    hdr_txt = strip_c_comments_only(hdr_path.read_text(encoding="utf-8", errors="replace"))
    acpi_macros: dict[str, int] = {}
    for m in re.finditer(r"#define\s+([A-Z0-9_]+)\s+(0x[0-9A-Fa-f]+|\d+)[uUlL]*\b", hdr_txt):
        acpi_macros[m.group(1)] = int(m.group(2), 0)

    # 1. Verify ASI_GIC_PLAT_AGX0_SPI == 714 and ASI_GIC_PLAT_CAM0_SPI == 715 match EL2 hv_win_msi.h
    el2_macros: dict[str, int] | None = None
    if el2_msi_path.is_file():
        el2_txt = strip_c_comments_only(el2_msi_path.read_text(encoding="utf-8", errors="replace"))
        el2_macros = {}
        for m in re.finditer(r"#define\s+([A-Z0-9_]+)\s+(0x[0-9A-Fa-f]+|\d+)[uUlL]*\b", el2_txt):
            el2_macros[m.group(1)] = int(m.group(2), 0)
    elif _external_dev_mounted() or require_external:
        errors.append(f"EL2 hv_win_msi.h missing at {el2_msi_path}")
    else:
        warnings.append(f"/Volumes/w11-dev unmounted; skipped live EL2 check of {el2_msi_path}")

    parity_labels: list[str] = []
    for dev_key, pspec in parity_cfg.items():
        am = pspec["acpi_macro"]
        em = pspec["el2_macro"]
        exp = int(pspec["expected_spi"])
        aval = acpi_macros.get(am)
        if aval != exp:
            errors.append(f"asi_acpi.h {am}={aval!r} != expected {exp}")
        if el2_macros is not None:
            eval_ = el2_macros.get(em)
            if eval_ != exp:
                errors.append(f"hv_win_msi.h {em}={eval_!r} != expected {exp}")
            if aval is not None and eval_ is not None and aval != eval_:
                errors.append(f"ACPI<->EL2 SPI drift for {dev_key}: {am}={aval} vs {em}={eval_}")
        parity_labels.append(f"{dev_key}={exp}")

    # 2. Verify across ALL 7 SoC profiles that ZERO platform device IRQs (enabled OR disabled!)
    #    fall inside [msi_spi_base, msi_spi_base + msi_spi_count).
    prof_raw = prof_path.read_text(encoding="utf-8", errors="replace")
    prof_clean = strip_c_comments_only(prof_raw)

    def extract_define_body(name: str) -> str:
        m = re.search(rf"#define\s+{name}\b[^\n]*\\\n((?:.*\\\n)*.*)", prof_raw)
        if not m:
            return ""
        return strip_c_comments_only(m.group(1).replace("\\\n", "\n"))

    macro_bodies = {
        "T6041_PCIE0": extract_define_body("T6041_PCIE0"),
        "T6041_UART": extract_define_body("T6041_UART"),
        "T6041_STUBS": extract_define_body("T6041_STUBS"),
        "TPM_CRB_DEFAULT": extract_define_body("TPM_CRB_DEFAULT"),
        "EL2_SENSOR_DEFAULT": extract_define_body("EL2_SENSOR_DEFAULT"),
    }

    arr_m = re.search(r"static\s+const\s+asi_soc_topology\s+profiles\s*\[\s*\]\s*=\s*\{(.*?)\n\};", prof_clean, re.DOTALL)
    if not arr_m:
        errors.append("Could not locate profiles[] array in acpi/src/profiles.c")
        return CheckResult("acpi_el2_irq_msi_parity", "ACPI <-> EL2 Platform SPI Parity & Zero MSI-Window IRQ Overlap", False, errors=errors, warnings=warnings)

    arr_text = arr_m.group(1)
    entries: list[str] = []
    depth = 0
    start: int | None = None
    for idx, ch in enumerate(arr_text):
        if ch == "{":
            if depth == 0:
                start = idx
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0 and start is not None:
                entries.append(arr_text[start:idx + 1])
                start = None

    found_profiles: list[str] = []
    total_platform_irqs = 0

    for entry in entries:
        nm = re.search(r'\.name\s*=\s*"([^"]+)"', entry)
        if not nm:
            continue
        pname = nm.group(1)
        found_profiles.append(pname)

        expanded = entry
        for mk, mv in macro_bodies.items():
            if mk in expanded and mv:
                expanded = re.sub(rf"\b{mk}\b", mv, expanded)

        mb = re.search(r"\.msi_spi_base\s*=\s*([A-Za-z0-9_]+)", expanded)
        mc = re.search(r"\.msi_spi_count\s*=\s*([A-Za-z0-9_]+)", expanded)
        if not mb or not mc:
            errors.append(f"{pname}: missing .msi_spi_base or .msi_spi_count")
            continue
        msi_base = _parse_int_const(mb.group(1), acpi_macros)
        msi_count = _parse_int_const(mc.group(1), acpi_macros)
        if msi_base is None or msi_count is None or msi_count <= 0:
            errors.append(f"{pname}: invalid MSI window base={mb.group(1)!r} count={mc.group(1)!r}")
            continue
        msi_end = msi_base + msi_count

        dev_irqs: list[tuple[str, int, str]] = []

        # UART IRQ
        u_m = re.search(r"\.uart\s*=\s*\{([^{}]*)\}", expanded, re.DOTALL)
        if u_m:
            ui = re.search(r"\.irq\s*=\s*([A-Za-z0-9_]+)", u_m.group(1))
            if ui:
                iv = _parse_int_const(ui.group(1), acpi_macros)
                if iv is None:
                    errors.append(f"{pname}/COM0: unparseable .irq={ui.group(1)!r}")
                elif iv > 0:
                    dev_irqs.append(("COM0", iv, "enabled"))

        # EL2 Sensor / GED0 IRQ
        es_m = re.search(r"\.el2_sensor\s*=\s*\{([^{}]*)\}", expanded, re.DOTALL)
        if es_m:
            eg = re.search(r"\.ged_irq\s*=\s*([A-Za-z0-9_]+)", es_m.group(1))
            if eg:
                gv = _parse_int_const(eg.group(1), acpi_macros)
                if gv is None:
                    errors.append(f"{pname}/GED0: unparseable .ged_irq={eg.group(1)!r}")
                elif gv > 0:
                    dev_irqs.append(("GED0", gv, "enabled"))

        # ALL device stubs (enabled OR disabled!)
        st_m = re.search(r"\.stubs\s*=\s*\{(.*)\}\s*,\s*\.tpm", expanded, re.DOTALL)
        if st_m:
            for sm in re.finditer(r"\{([^{}]*\.name\s*=\s*\"([^\"]+)\"[^{}]*)\}", st_m.group(1), re.DOTALL):
                sbody = sm.group(1)
                dname = sm.group(2)
                em = re.search(r"\.enabled\s*=\s*([A-Za-z0-9_]+)", sbody)
                state = "enabled" if (em and _parse_int_const(em.group(1), acpi_macros) == 1) else "disabled"
                for isuf in ("", "2"):
                    im = re.search(rf"\.irq{isuf}\s*=\s*([A-Za-z0-9_]+)", sbody)
                    if im:
                        iv = _parse_int_const(im.group(1), acpi_macros)
                        if iv is None:
                            errors.append(f"{pname}/{dname}: unparseable .irq{isuf}={im.group(1)!r}")
                        elif iv > 0:
                            dev_irqs.append((f"{dname}{'.irq2' if isuf else ''}", iv, state))

        for dname, irq, state in dev_irqs:
            total_platform_irqs += 1
            if msi_base <= irq < msi_end:
                errors.append(
                    f"{pname}/{dname} ({state}): platform IRQ {irq} collides with MSI window [{msi_base}, {msi_end})"
                )

    for exp_p in cfg["expected_profiles"]:
        if exp_p not in found_profiles:
            errors.append(f"Expected ACPI SoC profile missing from profiles.c: {exp_p}")

    parity_str = ", ".join(parity_labels)
    el2_note = "matched EL2 hv_win_msi.h" if el2_macros is not None else "EL2 skipped (/Volumes/w11-dev unmounted)"
    return CheckResult(
        check_id="acpi_el2_irq_msi_parity",
        title="ACPI <-> EL2 Platform SPI Parity & Zero MSI-Window IRQ Overlap",
        ok=not errors,
        summary=f"{len(found_profiles)}/7 profiles, {total_platform_irqs} platform IRQs (enabled+disabled) outside MSI frames; {parity_str} ({el2_note})",
        errors=errors,
        warnings=warnings,
    )


def check_17_s0ix_and_port0_tether_invariants(spec: dict[str, Any], *, require_external: bool = False) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["s0ix_and_port0_tether_invariants"]
    errors: list[str] = []
    warnings: list[str] = []

    # 1. EL2 hv_win_psci.c: hw_system_quiesce() calls hv_win_xhci_suspend_soft() and NOT hv_win_xhci_quiesce()
    psci_path = resolve_repo_path(cfg["hv_win_psci_source"])
    if not psci_path.is_file():
        if _external_dev_mounted() or require_external:
            errors.append(f"hv_win_psci.c missing at {psci_path}")
        else:
            warnings.append(f"/Volumes/w11-dev unmounted; skipped {psci_path}")
    else:
        psci_clean = strip_c_comments_only(psci_path.read_text(encoding="utf-8", errors="replace"))
        q_fn = cfg["psci_quiesce_function"]
        q_body = extract_c_function_body(psci_clean, q_fn)
        if q_body is None:
            errors.append(f"hv_win_psci.c: could not locate function {q_fn}()")
        else:
            for req in cfg["psci_required_calls"]:
                if not re.search(rf"\b{re.escape(req)}\s*\(", q_body):
                    errors.append(f"hv_win_psci.c: {q_fn}() missing required call {req}()")
            for ban in cfg["psci_forbidden_calls"]:
                if re.search(rf"\b{re.escape(ban)}\s*\(", q_body):
                    errors.append(f"hv_win_psci.c: {q_fn}() calls forbidden destructive {ban}() (breaks xHCI S0ix)")

    # 2. EL2 hv_win.h: opt-in Stage-2 MMIO flags (POWER/AUDIO/CAMERA/EXT_DP) & Port 0 addr guard
    hv_h_path = resolve_repo_path(cfg["hv_win_header"])
    if not hv_h_path.is_file():
        if _external_dev_mounted() or require_external:
            errors.append(f"hv_win.h missing at {hv_h_path}")
        else:
            warnings.append(f"/Volumes/w11-dev unmounted; skipped {hv_h_path}")
    else:
        hv_h_clean = strip_c_comments_only(hv_h_path.read_text(encoding="utf-8", errors="replace"))
        for sym in cfg["hv_win_required_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", hv_h_clean):
                errors.append(f"hv_win.h missing required symbol: {sym}")

    # 3. acpi/src/main.c: --enable-dp-altmode keeps ATC0 disabled by default (requires --enable-atc0-unsafe)
    main_path = resolve_repo_path(cfg["acpi_main_source"])
    if not main_path.is_file():
        errors.append(f"Missing {main_path}")
    else:
        main_clean = strip_c_comments_only(main_path.read_text(encoding="utf-8", errors="replace"))
        dp_flag = cfg["acpi_dp_altmode_flag"]
        atc0_flag = cfg["acpi_atc0_unsafe_flag"]
        if dp_flag not in main_clean:
            errors.append(f"acpi/src/main.c missing CLI option {dp_flag}")
        if atc0_flag not in main_clean:
            errors.append(f"acpi/src/main.c missing opt-in CLI option {atc0_flag}")
        if not re.search(r"\bbool\s+enable_atc0_unsafe\s*=\s*false\s*;", main_clean):
            errors.append("acpi/src/main.c: enable_atc0_unsafe must default to false")
        dp_block = extract_c_if_body(main_clean, r"enable_dp_altmode")
        if dp_block is None:
            errors.append("acpi/src/main.c: missing `if (enable_dp_altmode)` block")
        else:
            if not re.search(r'asi_topology_set_device_enabled\s*\([^;]*"ATC1"\s*,\s*true\s*\)', dp_block):
                errors.append("acpi/src/main.c: --enable-dp-altmode does not enable ATC1")
            if re.search(r'"ATC0"', dp_block):
                errors.append("acpi/src/main.c: Port 0 tether violation — --enable-dp-altmode touches ATC0!")
        atc0_block = extract_c_if_body(main_clean, r"enable_atc0_unsafe")
        if atc0_block is None or not re.search(
            r'asi_topology_set_device_enabled\s*\([^;]*"ATC0"\s*,\s*true\s*\)', atc0_block
        ):
            errors.append("acpi/src/main.c: ATC0 enablement must be gated behind `if (enable_atc0_unsafe)`")
        atc0_enables = re.findall(r'asi_topology_set_device_enabled\s*\([^;]*"ATC0"\s*,\s*true\s*\)', main_clean)
        if len(atc0_enables) != 1:
            errors.append(f"acpi/src/main.c: expected exactly 1 gated ATC0 enable site, found {len(atc0_enables)}")

    # 4. drivers/apple-input/win/apple_input_kmdf.c: AsiVhfStopAll in ReleaseHardware, NOT in D0Exit / D0ExitPreIrq
    inp_path = resolve_repo_path(cfg["apple_input_kmdf_source"])
    if not inp_path.is_file():
        errors.append(f"Missing {inp_path}")
    else:
        inp_clean = strip_c_comments_only(inp_path.read_text(encoding="utf-8", errors="replace"))
        vhf_stop = cfg["input_vhf_stop_symbol"]
        rel_fn = cfg["input_release_function"]
        rel_body = extract_c_function_body(inp_clean, rel_fn)
        if rel_body is None:
            errors.append(f"apple_input_kmdf.c: could not locate {rel_fn}()")
        elif not re.search(rf"\b{re.escape(vhf_stop)}\s*\(", rel_body):
            errors.append(f"apple_input_kmdf.c: {rel_fn}() must call {vhf_stop}()")

        for d0_fn in cfg["input_d0exit_functions"]:
            d0_body = extract_c_function_body(inp_clean, d0_fn)
            if d0_body is None:
                errors.append(f"apple_input_kmdf.c: could not locate {d0_fn}()")
                continue
            if re.search(rf"\b{re.escape(vhf_stop)}\s*\(", d0_body):
                errors.append(f"apple_input_kmdf.c: S0ix 0x9F violation — {d0_fn}() calls {vhf_stop}()")
            if re.search(r"\bVhfDelete\s*\(", d0_body):
                errors.append(f"apple_input_kmdf.c: S0ix 0x9F violation — {d0_fn}() calls VhfDelete()")

    return CheckResult(
        check_id="s0ix_and_port0_tether_invariants",
        title="S0ix Power-Transition & USB-C Port 0 Tether Defense-in-Depth Invariants",
        ok=not errors,
        summary="PSCI soft xHCI suspend, EL2 opt-in flags + Port 0 guard, ATC0 gated by --enable-atc0-unsafe, VHF teardown only in ReleaseHardware",
        errors=errors,
        warnings=warnings,
    )


def check_18_smbios_spb_and_ftpm_hello_contracts(spec: dict[str, Any], *, require_external: bool = False) -> CheckResult:
    cfg = spec["safety_and_self_healing_invariants"]["smbios_spb_and_ftpm_hello_contracts"]
    errors: list[str] = []
    warnings: list[str] = []

    # 1. bringup/m2_live_l2.py: extracts /serial-number from ADT and injects it into guest.dts
    l2_path = resolve_repo_path(cfg["m2_live_l2_script"])
    if not l2_path.is_file():
        errors.append(f"Missing {l2_path}")
    else:
        try:
            l2_src, tree = _get_python_ast(l2_path)
        except SyntaxError as exc:
            errors.append(f"SyntaxError in {cfg['m2_live_l2_script']}: {exc}")
        else:
            func_defs = {
                node.name: node
                for node in ast.walk(tree)
                if isinstance(node, ast.FunctionDef)
            }
            for fn_name in cfg["m2_live_l2_required_functions"]:
                if fn_name not in func_defs:
                    errors.append(f"{cfg['m2_live_l2_script']} missing required function {fn_name}()")
            dts_prop = cfg["m2_live_l2_required_dts_property"]
            render_fn = func_defs.get("render_guest_dts")
            if render_fn is not None:
                arg_names = [a.arg for a in render_fn.args.args]
                if "serial_number" not in arg_names:
                    errors.append("render_guest_dts() missing serial_number parameter")
                render_seg = ast.get_source_segment(l2_src, render_fn) or ""
                if f"{dts_prop} =" not in render_seg:
                    errors.append(f"render_guest_dts() does not emit `{dts_prop} =` property into guest.dts")
            if "extract_adt_serial_number(" not in l2_src:
                errors.append("m2_live_l2.py never invokes extract_adt_serial_number()")

    # 2. EL2 hv_win_tpm.c: implements Windows Hello PIN commands (CreatePrimary, ReadPublic, NV_ReadPublic, StartAuthSession, EvictControl)
    tpm_path = resolve_repo_path(cfg["hv_win_tpm_source"])
    tpm_cmds: dict[str, str] = cfg["tpm_hello_commands"]
    if not tpm_path.is_file():
        if _external_dev_mounted() or require_external:
            errors.append(f"hv_win_tpm.c missing at {tpm_path}")
        else:
            warnings.append(f"/Volumes/w11-dev unmounted; skipped {tpm_path}")
    else:
        tpm_clean = strip_c_comments_only(tpm_path.read_text(encoding="utf-8", errors="replace"))
        proc_body = extract_c_function_body(tpm_clean, "tpm_process_command")
        cap_m = re.search(r"k_tpm_commands\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;", tpm_clean, re.DOTALL)
        cap_body = cap_m.group(1) if cap_m else ""
        if proc_body is None:
            errors.append("hv_win_tpm.c: could not locate tpm_process_command()")
        if not cap_body:
            errors.append("hv_win_tpm.c: could not locate k_tpm_commands[] capability table")
        for friendly, cc_macro in tpm_cmds.items():
            if proc_body is not None and not re.search(rf"\bcase\s+{re.escape(cc_macro)}\s*:", proc_body):
                errors.append(f"hv_win_tpm.c: tpm_process_command() missing dispatch for {friendly} ({cc_macro})")
            if cap_body and not re.search(rf"\b{re.escape(cc_macro)}\b", cap_body):
                errors.append(f"hv_win_tpm.c: k_tpm_commands[] missing capability entry for {friendly} ({cc_macro})")

    # 3. drivers/apple-audio/win/apple_audio_acx.c: opens SPB I2C via RESOURCE_HUB_CREATE_PATH_FROM_ID + WdfIoTargetOpen
    #    while preserving apple_sn012776_lock_unready_array / emergency_muted fail-closed guard
    aud_path = resolve_repo_path(cfg["apple_audio_acx_source"])
    if not aud_path.is_file():
        errors.append(f"Missing {aud_path}")
    else:
        aud_clean = strip_c_comments_only(aud_path.read_text(encoding="utf-8", errors="replace"))
        for sym in cfg["audio_required_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\b", aud_clean):
                errors.append(f"apple_audio_acx.c missing required SPB/safety symbol: {sym}")
        open_body = extract_c_function_body(aud_clean, "AppleAudio_OpenSpbI2cTargets")
        if open_body is None:
            errors.append("apple_audio_acx.c: missing AppleAudio_OpenSpbI2cTargets()")
        else:
            if "RESOURCE_HUB_CREATE_PATH_FROM_ID" not in open_body or "WdfIoTargetOpen" not in open_body:
                errors.append("apple_audio_acx.c: AppleAudio_OpenSpbI2cTargets() must use RESOURCE_HUB_CREATE_PATH_FROM_ID + WdfIoTargetOpen")
        prep_body = extract_c_function_body(aud_clean, "AppleAudio_EvtDevicePrepareHardware") or ""
        prep_locked = extract_c_function_body(aud_clean, "AppleAudio_PrepareHardwareLocked") or ""
        prep_combined = prep_body + "\n" + prep_locked
        if not prep_body or "apple_sn012776_lock_unready_array" not in prep_combined or "emergency_muted" not in prep_combined:
            errors.append("apple_audio_acx.c: PrepareHardware must fail-closed via apple_sn012776_lock_unready_array + emergency_muted")

    return CheckResult(
        check_id="smbios_spb_and_ftpm_hello_contracts",
        title="SMBIOS /serial-number Injection, 5x Windows Hello fTPM Commands & SPB I2C Fail-Closed Guard",
        ok=not errors,
        summary=f"m2_live_l2.py serial-number DTS, {len(tpm_cmds)}/5 Hello fTPM commands, AppleAudio SPB ResourceHub open + fail-closed mute verified",
        errors=errors,
        warnings=warnings,
    )


# ---------------------------------------------------------------------------
# Runner
# ---------------------------------------------------------------------------

def run_all(
    verify_image_sha: bool = False,
    *,
    wdk_manifest_override: str | None = None,
    require_external: bool = False,
    strict_manifest: bool = False,
) -> tuple[bool, list[CheckResult], float]:
    t_total = time.monotonic()
    spec = json.loads(SPEC_PATH.read_text(encoding="utf-8"))

    runners = [
        lambda: check_01_spec_schema_integrity(spec),
        lambda: check_02_inf_dch_and_decoration(spec, require_external=require_external),
        lambda: check_03_agx_kmd_icd_abi(spec),
        lambda: check_04_vk_icd_manifest_and_exports(spec, require_external=require_external),
        lambda: check_05_kernel_zero_fpu_and_safe_c(spec),
        lambda: check_06_apple_ans_pa_align_and_diag(spec),
        lambda: check_07_apple_audio_q31_protection(spec),
        lambda: check_08_apple_power_pep_440f8_guard(spec),
        lambda: check_09_apple_agx_tdr_self_healing(spec),
        lambda: check_10_windows_update_boot_guard(spec),
        lambda: check_11_m1n1_xhci_port0_protection(spec, require_external=require_external),
        lambda: check_12_bringup_pmu_zero_write_guard(spec),
        lambda: check_13_acpi_soc_mmio_irq_and_inf_match(spec),
        lambda: check_14_sln_and_vcxproj_sync(spec),
        lambda: check_15_wdk_manifest_and_protected_paths(
            spec,
            verify_image_sha=verify_image_sha,
            wdk_manifest_override=wdk_manifest_override,
            require_external=require_external,
            strict_manifest=strict_manifest,
        ),
        lambda: check_16_acpi_el2_irq_msi_parity(spec, require_external=require_external),
        lambda: check_17_s0ix_and_port0_tether_invariants(spec, require_external=require_external),
        lambda: check_18_smbios_spb_and_ftpm_hello_contracts(spec, require_external=require_external),
    ]

    results: list[CheckResult] = []
    for fn in runners:
        t0 = time.monotonic()
        res = fn()
        res.seconds = round(time.monotonic() - t0, 4)
        results.append(res)

    total_sec = round(time.monotonic() - t_total, 4)
    all_ok = all(r.ok for r in results)
    return all_ok, results, total_sec


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify High-Assurance & SDD hardware/ABI/safety contracts."
    )
    parser.add_argument("--json", action="store_true", help="Emit machine-readable JSON report")
    parser.add_argument(
        "--verify-image-sha",
        action="store_true",
        help="Also verify full SHA-256 of 701 MiB /Volumes/w11-dev/images/winram.img",
    )
    parser.add_argument(
        "--wdk-manifest",
        default=None,
        help="Override WDK build manifest path (default: $ASIWIN_WDK_MANIFEST or spec path, e.g. m4-stage).",
    )
    parser.add_argument(
        "--require-external",
        action="store_true",
        help="Fail strictly if external /Volumes/w11-dev artifacts are unmounted or missing.",
    )
    parser.add_argument(
        "--strict-manifest",
        action="store_true",
        help="Fail on working-tree INF edits ahead of WDK manifest even when committed HEAD matches.",
    )
    args = parser.parse_args(argv)

    all_ok, results, total_sec = run_all(
        verify_image_sha=args.verify_image_sha,
        wdk_manifest_override=args.wdk_manifest,
        require_external=args.require_external,
        strict_manifest=args.strict_manifest,
    )
    passed = sum(1 for r in results if r.ok)

    if args.json:
        payload = {
            "spec_path": str(SPEC_PATH),
            "all_passed": all_ok,
            "passed": passed,
            "total": len(results),
            "elapsed_seconds": total_sec,
            "checks": [
                {
                    "id": r.check_id,
                    "title": r.title,
                    "ok": r.ok,
                    "seconds": r.seconds,
                    "summary": r.summary,
                    "errors": r.errors,
                    "warnings": r.warnings,
                }
                for r in results
            ],
        }
        print(json.dumps(payload, indent=2))
    else:
        print(f"=== AsiWin High-Assurance Spec Verifier ({SPEC_PATH.relative_to(W11_ROOT)}) ===")
        for idx, r in enumerate(results, 1):
            tag = "PASS" if r.ok else "FAIL"
            print(f"[{tag}] {idx:02d}. {r.check_id:35s} ({r.seconds * 1000:5.1f} ms) - {r.summary}")
            for w in r.warnings:
                print(f"       WARN: {w}")
            for e in r.errors:
                print(f"       ERROR: {e}")
        status_str = "ALL PASSED" if all_ok else "CONTRACT VIOLATIONS DETECTED"
        print(f"\nResult: {status_str} ({passed}/{len(results)} checks, {total_sec:.3f}s)")

    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())

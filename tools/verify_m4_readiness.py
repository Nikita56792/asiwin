#!/usr/bin/env python3
"""
High-Assurance M4 Real-Silicon Readiness & Failure-Mode Contract Verifier.

Zero external dependencies (Python 3 stdlib only).
Statically checks all 6 real-silicon M4 invariants across:
  - w11-m4    (ACPI DSDTs/profiles, driver INFs & SoC profiles, 1TR scripts, bringup)
  - m1n1-m4   (cpufreq, pcie, hv_win.h accel guard, hv_vm.c S2PIE/DFSC, xHCI Port 0)
  - Glass-m4  (agxw_va_layout_from_params G16 non-overlap, agxw_agx3_params M4 chip IDs)

Usage:
    python3 tools/verify_m4_readiness.py
    python3 tools/verify_m4_readiness.py --json
    python3 tools/verify_m4_readiness.py --run-unit-tests
"""
from __future__ import annotations

import argparse
import ast
from dataclasses import asdict, dataclass, field
import importlib.util
import json
from pathlib import Path
import re
import subprocess
import sys
from typing import Any

W11_ROOT_DEFAULT = Path(__file__).resolve().parent.parent
M1N1_M4_DEFAULT = Path("/Volumes/w11-dev/m1n1/m1n1-m4")
GLASS_M4_DEFAULT = Path("/Volumes/w11-dev/borealis-build/Glass-m4")

GICV3_SPI_MAX_EXCLUSIVE = 1020  # Valid ARM GICv3 INTIDs for SPIs are 32..1019 (< 1020)

_RE_C_COMMENTS_ONLY = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)
_RE_C_COMMENTS_AND_STRINGS = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
    re.DOTALL,
)
_BANNED_1TR_TOKENS = ("sha256", "shasum", "readlink", "diff", "cmp")
_BANNED_PMU_IMPORTS = {"m1n1.setup", "m1n1.hw.pmu"}


@dataclass
class CheckResult:
    check_id: str
    title: str
    ok: bool
    summary: str = ""
    errors: list[str] = field(default_factory=list)
    details: dict[str, Any] = field(default_factory=dict)


def strip_comments(src: str) -> str:
    """Remove C/ASL line and block comments while preserving string literals."""
    return _RE_C_COMMENTS_ONLY.sub(" ", src)


def strip_comments_and_strings(src: str) -> str:
    """Remove C/ASL comments and quoted strings."""
    return _RE_C_COMMENTS_AND_STRINGS.sub(" ", src)


def _extract_balanced_block(src: str, open_brace_idx: int) -> str | None:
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
                    return src[open_brace_idx + 1 : i]
        i += 1
    return None


def extract_c_function_body(clean_src: str, func_name: str) -> str | None:
    """Extract body of C function `func_name(...) { ... }` from comment-stripped C source."""
    n = len(clean_src)
    for m in re.finditer(rf"\b{re.escape(func_name)}\s*\(", clean_src):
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


def _parse_int_macros(header_text: str) -> dict[str, int]:
    clean = strip_comments(header_text)
    macros: dict[str, int] = {}
    for m in re.finditer(
        r"#define\s+([A-Z0-9_]+)\s+\(?\s*(0x[0-9A-Fa-f]+|\d+)[uUlL]*\s*\)?",
        clean,
    ):
        macros[m.group(1)] = int(m.group(2), 0)
    return macros


def _resolve_int_token(tok: str, macros: dict[str, int]) -> int | None:
    s = tok.strip().rstrip("uUlL")
    if s in macros:
        return macros[s]
    try:
        return int(s, 0)
    except ValueError:
        return None


# ---------------------------------------------------------------------------
# Check 1: Zero ACPI IRQs >= 1020 in M4 DSDTs & acpi/src/profiles.c
# ---------------------------------------------------------------------------


def check_1_acpi_irqs_under_1020(w11_root: Path) -> CheckResult:
    """Verify every ACPI Interrupt/IRQ in M4 DSDTs and acpi/src/profiles.c is < 1020."""
    errors: list[str] = []
    checked_irqs = 0

    dsdt_names = ("DsdtT8132.asl", "DsdtT6040.asl", "DsdtT6041.asl")
    for name in dsdt_names:
        asl_path = w11_root / "firmware" / "AsiWinPkg" / "AcpiTables" / name
        if not asl_path.is_file():
            errors.append(f"Missing M4 ACPI table: {asl_path}")
            continue
        clean = strip_comments(asl_path.read_text(encoding="utf-8", errors="replace"))
        for m in re.finditer(
            r"\b(?:Interrupt|IRQNoFlags|IRQ)\s*\([^)]*\)\s*\{([^}]*)\}",
            clean,
            re.DOTALL,
        ):
            for raw_tok in re.split(r"[\s,]+", m.group(1).strip()):
                if not raw_tok:
                    continue
                val = _resolve_int_token(raw_tok, {})
                if val is None:
                    continue
                checked_irqs += 1
                if val >= GICV3_SPI_MAX_EXCLUSIVE:
                    errors.append(
                        f"{name}: ACPI IRQ {val} >= {GICV3_SPI_MAX_EXCLUSIVE} (exceeds GICv3 SPI limit)"
                    )

    prof_path = w11_root / "acpi" / "src" / "profiles.c"
    hdr_path = w11_root / "acpi" / "include" / "asi_acpi.h"
    macros: dict[str, int] = {}
    if hdr_path.is_file():
        macros = _parse_int_macros(hdr_path.read_text(encoding="utf-8", errors="replace"))

    if not prof_path.is_file():
        errors.append(f"Missing ACPI profiles source: {prof_path}")
    else:
        prof_clean = strip_comments(prof_path.read_text(encoding="utf-8", errors="replace"))
        # Scalar IRQ fields: .irq = X, .irq2 = X, .ged_irq = X
        for m in re.finditer(r"\.(?:irq|irq2|ged_irq)\s*=\s*([A-Za-z0-9_xX]+)", prof_clean):
            val = _resolve_int_token(m.group(1), macros)
            if val is None:
                continue
            checked_irqs += 1
            if val >= GICV3_SPI_MAX_EXCLUSIVE:
                errors.append(
                    f"acpi/src/profiles.c: {m.group(0)} resolves to {val} >= {GICV3_SPI_MAX_EXCLUSIVE}"
                )
        # Array IRQ fields: .irqs = { A, B, ... }
        for m in re.finditer(r"\.irqs\s*=\s*\{([^}]*)\}", prof_clean, re.DOTALL):
            for raw_tok in re.split(r"[\s,]+", m.group(1).strip()):
                if not raw_tok:
                    continue
                val = _resolve_int_token(raw_tok, macros)
                if val is None:
                    continue
                checked_irqs += 1
                if val >= GICV3_SPI_MAX_EXCLUSIVE:
                    errors.append(
                        f"acpi/src/profiles.c: .irqs entry {raw_tok!r} resolves to {val} >= {GICV3_SPI_MAX_EXCLUSIVE}"
                    )

    return CheckResult(
        check_id="m4_acpi_irqs_under_1020",
        title="Zero ACPI IRQs >= 1020 in DsdtT8132/T6040/T6041 & acpi/src/profiles.c",
        ok=not errors,
        summary=f"Checked {checked_irqs} ACPI IRQ entries across M4 DSDTs and profiles.c",
        errors=errors,
        details={"checked_irqs": checked_irqs},
    )


# ---------------------------------------------------------------------------
# Check 2: T8132, T6040, T6041 across required driver INFs & SoC profiles
# ---------------------------------------------------------------------------


def check_2_m4_infs_and_soc_profiles(w11_root: Path) -> CheckResult:
    """Verify T8132, T6040, and T6041 are present across required INFs and SoC profiles."""
    errors: list[str] = []

    soc_keyed_infs: dict[str, tuple[str, ...]] = {
        "drivers/apple-ans/win/AppleAns.inf": ("APPL8132", "APPL6040", "APPL6041"),
        "drivers/apple-audio/win/AppleAudio.inf": ("APA08132", "APA06040", "APA06041"),
        "drivers/apple-camera/win/AppleCamera.inf": ("APC08132", "APC06040", "APC06041"),
        "drivers/apple-media/win/AppleMedia.inf": ("APM08132", "APM06040", "APM06041"),
        "drivers/apple-ane/win/AppleAne.inf": ("APN08132", "APN06040", "APN06041"),
        "drivers/apple-agx/win/AppleAgx.inf": ("APG08132", "APG06040", "APG06041"),
    }
    generic_or_pci_infs: dict[str, tuple[str, ...]] = {
        "drivers/apple-power/win/ApplePower.inf": ("APPL0006", "APPL0007", "APPL0008", "APPL000C"),
        "drivers/apple-input/win/AppleInput.inf": ("APPL0004",),
        "drivers/apple-wlan-bt/win/AppleWlanBt.inf": ("DEV_4434", "DEV_5F72"),
        "drivers/apple-wlan-bt/win_bt/AppleBt.inf": ("DEV_5F72",),
    }

    for rel, required_hids in {**soc_keyed_infs, **generic_or_pci_infs}.items():
        inf_path = w11_root / rel
        if not inf_path.is_file():
            errors.append(f"Missing required driver INF: {rel}")
            continue
        non_comment = "\n".join(
            line.split(";", 1)[0]
            for line in inf_path.read_text(encoding="utf-8", errors="replace").splitlines()
        ).upper()
        for hid in required_hids:
            if hid.upper() not in non_comment:
                errors.append(f"{rel}: missing required HW ID {hid}")

    # Check hardware/soc_profiles.json
    soc_json_path = w11_root / "hardware" / "soc_profiles.json"
    if not soc_json_path.is_file():
        errors.append("Missing hardware/soc_profiles.json")
    else:
        try:
            data = json.loads(soc_json_path.read_text(encoding="utf-8"))
            socs = data.get("socs") or {}
            for key, want_chip in (("t8132", 0x8132), ("t6040", 0x6040), ("t6041", 0x6041)):
                if key not in socs:
                    errors.append(f"hardware/soc_profiles.json: missing '{key}' SoC profile")
                else:
                    got = int(str(socs[key].get("chip_id", "0")), 0)
                    if got != want_chip:
                        errors.append(
                            f"hardware/soc_profiles.json[{key}]: chip_id={got:#x} != {want_chip:#x}"
                        )
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            errors.append(f"hardware/soc_profiles.json parse error: {exc}")

    # Check acpi/src/profiles.c has profiles for t8132, t6040, t6041
    acpi_prof = w11_root / "acpi" / "src" / "profiles.c"
    if not acpi_prof.is_file():
        errors.append("Missing acpi/src/profiles.c")
    else:
        txt = strip_comments(acpi_prof.read_text(encoding="utf-8", errors="replace"))
        for soc_prefix in ("t8132", "t6040", "t6041"):
            if not re.search(rf'\.name\s*=\s*"{soc_prefix}', txt):
                errors.append(f"acpi/src/profiles.c: missing '{soc_prefix}' topology profile")

    # Check core driver SoC tables
    core_soc_tables = (
        "drivers/apple-ans/core/ans_soc.c",
        "drivers/apple-power/core/apple_dvfs_pep.c",
        "drivers/apple-agx/core/agx_hw_profile.c",
        "drivers/apple-ane/core/apple_ane_soc.c",
        "drivers/apple-media/core/apple_media_soc.c",
    )
    for rel in core_soc_tables:
        p = w11_root / rel
        if not p.is_file():
            errors.append(f"Missing core SoC table: {rel}")
            continue
        c_txt = strip_comments(p.read_text(encoding="utf-8", errors="replace")).upper()
        for tok in ("8132", "6040", "6041"):
            if tok not in c_txt:
                errors.append(f"{rel}: missing M4 SoC token '{tok}'")

    return CheckResult(
        check_id="m4_infs_and_soc_profiles",
        title="T8132 / T6040 / T6041 Present Across Driver INFs & SoC Profiles",
        ok=not errors,
        summary="Checked 10 driver INFs, hardware/soc_profiles.json, acpi/src/profiles.c, and 5 core SoC tables",
        errors=errors,
    )


# ---------------------------------------------------------------------------
# Check 3: m1n1-m4 Real-Silicon Invariants
# ---------------------------------------------------------------------------


def check_3_m1n1_m4_invariants(
    m1n1_root: Path,
    *,
    require_external: bool = False,
) -> CheckResult:
    """Verify m1n1-m4 cpufreq, pcie, hv_win.h accel guard, hv_vm.c S2PIE/DFSC=0x10, and Port 0 skip_mask=1u."""
    if not m1n1_root.exists() and not require_external and not Path("/Volumes/w11-dev").exists():
        return CheckResult(
            check_id="m1n1_m4_invariants",
            title="m1n1-m4 Real-Silicon Invariants (cpufreq, pcie, hv_win.h, hv_vm.c S2PIE/DFSC, Port 0)",
            ok=True,
            summary="Skipped in portable CI mode (external m1n1-m4 checkout not mounted)",
            details={"skipped": True},
        )
    errors: list[str] = []

    # 3a. cpufreq.c has T8132 and T6041
    cpufreq_p = m1n1_root / "src" / "cpufreq.c"
    if not cpufreq_p.is_file():
        errors.append(f"Missing {cpufreq_p}")
    else:
        txt = strip_comments(cpufreq_p.read_text(encoding="utf-8", errors="replace"))
        for sym in ("T8132", "T6041"):
            if not re.search(rf"\bcase\s+{sym}\s*:", txt):
                errors.append(f"m1n1-m4 src/cpufreq.c: missing 'case {sym}:'")

    # 3b. pcie.c has apcie,t6041
    pcie_p = m1n1_root / "src" / "pcie.c"
    if not pcie_p.is_file():
        errors.append(f"Missing {pcie_p}")
    else:
        txt = strip_comments(pcie_p.read_text(encoding="utf-8", errors="replace"))
        if '"apcie,t6041"' not in txt:
            errors.append('m1n1-m4 src/pcie.c: missing "apcie,t6041" compatible match')

    # 3c. hv_win.h has 0x8132 in accel guard
    hv_win_h = m1n1_root / "src" / "hv" / "hv_win.h"
    if not hv_win_h.is_file():
        errors.append(f"Missing {hv_win_h}")
    else:
        txt = strip_comments(hv_win_h.read_text(encoding="utf-8", errors="replace"))
        body = extract_c_function_body(txt, "hv_win_accel_mmio_allowed")
        if body is None:
            errors.append("m1n1-m4 src/hv/hv_win.h: missing hv_win_accel_mmio_allowed()")
        elif "0x8132" not in body:
            errors.append("m1n1-m4 src/hv/hv_win.h: hv_win_accel_mmio_allowed() missing 0x8132 guard")

    # 3d. hv_vm.c clears S2PIE and logs DFSC=0x10
    hv_vm_c = m1n1_root / "src" / "hv" / "hv_vm.c"
    if not hv_vm_c.is_file():
        errors.append(f"Missing {hv_vm_c}")
    else:
        raw_vm = hv_vm_c.read_text(encoding="utf-8", errors="replace")
        clean_vm = strip_comments(raw_vm)
        if "S2PIE" not in clean_vm:
            errors.append("m1n1-m4 src/hv/hv_vm.c: missing VTCR_EL2 S2PIE clear")
        if (
            "DFSC=0x10" not in raw_vm
            and not ("ESR_ISS_DABORT_DFSC" in raw_vm and "synchronous external abort" in raw_vm.lower())
        ):
            errors.append("m1n1-m4 src/hv/hv_vm.c: missing DFSC=0x10 diagnostic log")

    # 3e. hv_win_xhci.c enforces Port 0 skip_mask = 1u
    xhci_c = m1n1_root / "src" / "hv" / "hv_win_xhci.c"
    if not xhci_c.is_file():
        errors.append(f"Missing {xhci_c}")
    else:
        clean_xhci = strip_comments(xhci_c.read_text(encoding="utf-8", errors="replace"))
        if not re.search(r"\bu32\s+skip_mask\s*=\s*1u\s*;", clean_xhci):
            errors.append("m1n1-m4 src/hv/hv_win_xhci.c: missing Port 0 'u32 skip_mask = 1u;'")

    return CheckResult(
        check_id="m1n1_m4_invariants",
        title="m1n1-m4 Real-Silicon Invariants (cpufreq, pcie, hv_win.h, hv_vm.c S2PIE/DFSC, Port 0)",
        ok=not errors,
        summary="Checked cpufreq.c, pcie.c, hv_win.h, hv_vm.c, and hv_win_xhci.c in m1n1-m4",
        errors=errors,
    )


# ---------------------------------------------------------------------------
# Check 4: Glass-m4 G16 VA Layout & AGX3 Params Invariants
# ---------------------------------------------------------------------------


def check_4_glass_m4_invariants(
    glass_root: Path,
    *,
    require_external: bool = False,
) -> CheckResult:
    """Verify Glass-m4 agxw_va_layout_from_params() G16 non-overlap & agxw_agx3_params.c M4 chip IDs."""
    if not glass_root.exists() and not require_external and not Path("/Volumes/w11-dev").exists():
        return CheckResult(
            check_id="glass_m4_g16_invariants",
            title="Glass-m4 agxw_va_layout_from_params(G16) & agxw_agx3_params(0x8132/0x6040/0x6041)",
            ok=True,
            summary="Skipped in portable CI mode (external Glass-m4 checkout not mounted)",
            details={"skipped": True},
        )
    errors: list[str] = []

    contract_c = glass_root / "drivers" / "AppleAgxWddm" / "core" / "agxw_contract.c"
    contract_h = glass_root / "drivers" / "AppleAgxWddm" / "core" / "agxw_contract.h"
    params_c = glass_root / "drivers" / "AppleAgxWddm" / "core" / "agxw_agx3_params.c"

    if not contract_c.is_file():
        errors.append(f"Missing {contract_c}")
    else:
        txt = strip_comments(contract_c.read_text(encoding="utf-8", errors="replace"))
        body = extract_c_function_body(txt, "agxw_va_layout_from_params")
        if body is None:
            errors.append("Glass-m4 agxw_contract.c: missing agxw_va_layout_from_params()")
        else:
            if not re.search(r"\bgpu_generation\s*==\s*16u?\b", body):
                errors.append(
                    "Glass-m4 agxw_contract.c: agxw_va_layout_from_params() does not explicitly handle gpu_generation == 16"
                )
            # Verify driver range ordering & non-overlap checks exist inside agxw_va_layout_from_params
            if "vm_start > drv_start" not in body or "drv_end > vm_end" not in body:
                errors.append(
                    "Glass-m4 agxw_contract.c: agxw_va_layout_from_params() missing drv_start/drv_end containment guards"
                )

        # Also validate numeric driver range constants in agxw_contract.h if present
        if contract_h.is_file():
            htxt = strip_comments(contract_h.read_text(encoding="utf-8", errors="replace"))
            consts: dict[str, int] = {}
            for m in re.finditer(
                r"#define\s+(AGXW_[A-Z0-9_]+)\s+UINT64_C\((0x[0-9A-Fa-f]+|\d+)\)",
                htxt,
            ):
                consts[m.group(1)] = int(m.group(2), 0)
            for prefix in ("AGXW_G16", "AGXW_J616", "AGXW_J604"):
                s_k = f"{prefix}_DRIVER_START"
                e_k = f"{prefix}_DRIVER_END"
                if s_k in consts and e_k in consts and consts[s_k] >= consts[e_k]:
                    errors.append(f"Glass-m4 agxw_contract.h: {s_k} >= {e_k}")

    if not params_c.is_file():
        errors.append(f"Missing {params_c}")
    else:
        ptxt = strip_comments(params_c.read_text(encoding="utf-8", errors="replace")).lower()
        for chip in ("0x8132", "0x6040", "0x6041"):
            if chip not in ptxt:
                errors.append(f"Glass-m4 agxw_agx3_params.c: does not admit chip ID {chip}")

    return CheckResult(
        check_id="glass_m4_g16_invariants",
        title="Glass-m4 agxw_va_layout_from_params(G16) & agxw_agx3_params(0x8132/0x6040/0x6041)",
        ok=not errors,
        summary="Checked agxw_contract.c/h and agxw_agx3_params.c in Glass-m4",
        errors=errors,
    )


# ---------------------------------------------------------------------------
# Check 5: setup_win11_boot_entry.py 1TR macOS 26+/27+ Safety
# ---------------------------------------------------------------------------


def check_5_boot_entry_1tr_safety(w11_root: Path) -> CheckResult:
    """Verify setup_win11_boot_entry.py emits ZERO sha256/shasum/readlink/diff/cmp in 1TR scripts."""
    errors: list[str] = []
    boot_entry = w11_root / "tools" / "boot_entry" / "setup_win11_boot_entry.py"
    if not boot_entry.is_file():
        return CheckResult(
            check_id="boot_entry_1tr_safety",
            title="setup_win11_boot_entry.py macOS 26+ 1TR Script Safety",
            ok=False,
            errors=[f"Missing {boot_entry}"],
        )

    spec = importlib.util.spec_from_file_location("asiwin_verify_boot_entry", boot_entry)
    if spec is None or spec.loader is None:
        return CheckResult(
            check_id="boot_entry_1tr_safety",
            title="setup_win11_boot_entry.py macOS 26+ 1TR Script Safety",
            ok=False,
            errors=[f"Unable to load {boot_entry}"],
        )
    mod = importlib.util.module_from_spec(spec)
    sys.modules["asiwin_verify_boot_entry"] = mod
    try:
        spec.loader.exec_module(mod)
    except Exception as exc:
        return CheckResult(
            check_id="boot_entry_1tr_safety",
            title="setup_win11_boot_entry.py macOS 26+ 1TR Script Safety",
            ok=False,
            errors=[f"Import error in {boot_entry}: {exc}"],
        )

    scripts: dict[str, str] = {
        "step2_direct.sh": mod.render_step2_script(
            vgid="11111111-2222-3333-4444-555555555555",
            preboot_uuid="AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE",
            stub_label="Win11Verify",
            expected_boot_md5="d41d8cd98f00b204e9800998ecf8427e",
            boot_mode="direct",
        ),
        "step2_chainload.sh": mod.render_step2_script(
            vgid="11111111-2222-3333-4444-555555555555",
            preboot_uuid="AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE",
            stub_label="Win11Verify",
            expected_boot_md5="d41d8cd98f00b204e9800998ecf8427e",
            boot_mode="chainload",
        ),
        "step2_launcher.sh": mod.render_step2_launcher_sh(),
        "root_step2.sh": mod.render_root_step2_wrapper(),
    }

    for sname, stext in scripts.items():
        low = stext.lower()
        for banned in _BANNED_1TR_TOKENS:
            if banned in low:
                errors.append(f"{sname}: contains forbidden 1TR command/token {banned!r}")
        if sname in ("step2_direct.sh", "step2_chainload.sh") and "md5 -q" not in stext:
            errors.append(f"{sname}: missing 1TR-safe 'md5 -q' verification")

    return CheckResult(
        check_id="boot_entry_1tr_safety",
        title="setup_win11_boot_entry.py Zero sha256/shasum/readlink/diff/cmp in 1TR Scripts",
        ok=not errors,
        summary="Rendered 4 1TR script variants; verified md5 -q + zero banned 1TR utilities",
        errors=errors,
    )


# ---------------------------------------------------------------------------
# Check 6: bringup/m4_live_l2.py Check 12 AST Guard & M4 Parity
# ---------------------------------------------------------------------------


def check_6_m4_live_l2_check12_and_tests(
    w11_root: Path,
    *,
    run_unit_tests: bool = False,
) -> CheckResult:
    """Verify bringup/m4_live_l2.py passes Check 12 AST guard (no m1n1.setup/hw.pmu) and tests."""
    errors: list[str] = []
    script = w11_root / "bringup" / "m4_live_l2.py"
    if not script.is_file():
        return CheckResult(
            check_id="m4_live_l2_check12_and_tests",
            title="bringup/m4_live_l2.py Check 12 AST Guard & M4 Tooling Readiness",
            ok=False,
            errors=[f"Missing {script}"],
        )

    src = script.read_text(encoding="utf-8", errors="replace")
    try:
        tree = ast.parse(src, filename=str(script))
    except SyntaxError as exc:
        errors.append(f"SyntaxError in bringup/m4_live_l2.py: {exc}")
        tree = None

    if tree is not None:
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    if alias.name in _BANNED_PMU_IMPORTS or any(
                        alias.name.startswith(b + ".") for b in _BANNED_PMU_IMPORTS
                    ):
                        errors.append(f"Check 12 VIOLATION: imports banned module {alias.name}")
            elif isinstance(node, ast.ImportFrom):
                mod_name = node.module or ""
                if mod_name in _BANNED_PMU_IMPORTS or any(
                    mod_name.startswith(b + ".") for b in _BANNED_PMU_IMPORTS
                ):
                    errors.append(f"Check 12 VIOLATION: imports from banned module {mod_name}")

    if "m1n1.setup" not in src or "m1n1.hw.pmu" not in src or "sys.modules" not in src:
        errors.append("bringup/m4_live_l2.py: missing runtime sys.modules guard for m1n1.setup / m1n1.hw.pmu")

    for required_tok in ("t8132", "t6040", "t6041", "0x02000000", "--enable-vgic-direct-icc", "--adt-dump"):
        if required_tok not in src:
            errors.append(f"bringup/m4_live_l2.py: missing M4 parity token {required_tok!r}")

    test_file = w11_root / "bringup" / "test_m4_readiness.py"
    if not test_file.is_file():
        errors.append("Missing bringup/test_m4_readiness.py")
    else:
        try:
            ast.parse(test_file.read_text(encoding="utf-8", errors="replace"), filename=str(test_file))
        except SyntaxError as exc:
            errors.append(f"SyntaxError in bringup/test_m4_readiness.py: {exc}")

    if run_unit_tests and not errors:
        proc = subprocess.run(
            [sys.executable, "-m", "pytest", "-q", str(w11_root / "bringup")],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            errors.append(f"pytest bringup/ failed (rc={proc.returncode}): {proc.stdout}\n{proc.stderr}")

    return CheckResult(
        check_id="m4_live_l2_check12_and_tests",
        title="bringup/m4_live_l2.py Check 12 AST Guard & Unit Tests",
        ok=not errors,
        summary="AST-verified zero m1n1.setup/hw.pmu imports, runtime guard, and M4 parity tokens",
        errors=errors,
    )


def run_all_checks(
    *,
    w11_root: Path = W11_ROOT_DEFAULT,
    m1n1_root: Path = M1N1_M4_DEFAULT,
    glass_root: Path = GLASS_M4_DEFAULT,
    run_unit_tests: bool = False,
    require_external: bool = False,
) -> dict[str, Any]:
    results = [
        check_1_acpi_irqs_under_1020(w11_root),
        check_2_m4_infs_and_soc_profiles(w11_root),
        check_3_m1n1_m4_invariants(m1n1_root, require_external=require_external),
        check_4_glass_m4_invariants(glass_root, require_external=require_external),
        check_5_boot_entry_1tr_safety(w11_root),
        check_6_m4_live_l2_check12_and_tests(w11_root, run_unit_tests=run_unit_tests),
    ]
    passed = sum(1 for r in results if r.ok)
    return {
        "schema": "asiwin.m4-readiness/1",
        "ok": all(r.ok for r in results),
        "passed": passed,
        "total": len(results),
        "roots": {
            "w11_m4": str(w11_root),
            "m1n1_m4": str(m1n1_root),
            "glass_m4": str(glass_root),
        },
        "checks": [asdict(r) for r in results],
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="High-assurance M4 real-silicon readiness & failure-mode contract verifier."
    )
    ap.add_argument("--w11-root", type=Path, default=W11_ROOT_DEFAULT)
    ap.add_argument("--m1n1-root", type=Path, default=M1N1_M4_DEFAULT)
    ap.add_argument("--glass-root", type=Path, default=GLASS_M4_DEFAULT)
    ap.add_argument("--run-unit-tests", action="store_true")
    ap.add_argument("--require-external", action="store_true")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)

    report = run_all_checks(
        w11_root=args.w11_root,
        m1n1_root=args.m1n1_root,
        glass_root=args.glass_root,
        run_unit_tests=args.run_unit_tests,
        require_external=args.require_external,
    )

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== ASIWIN M4 Readiness Verifier ({report['passed']}/{report['total']} checks passed) ===")
        for chk in report["checks"]:
            tag = "PASS" if chk["ok"] else "FAIL"
            print(f"  [{tag}] {chk['check_id']}: {chk['title']}")
            if chk.get("summary"):
                print(f"         {chk['summary']}")
            for err in chk["errors"]:
                print(f"         ERROR: {err}")

    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Tier B — Automated Parallels Windows 11 ARM64 WDK 10.0.28000 Builder & Test-Signer.

Modes:
  --check         Strictly READ-ONLY inspection of `prlctl` VM configuration,
                  discovered `.vcxproj`/`.inf` driver projects, `AsiWinDrivers.sln`,
                  and `SignAndStage.ps1`. NEVER starts, stops, or modifies the VM.
  --generate-sln  Generates/refreshes `AsiWinDrivers.sln` from all `.vcxproj`
                  files discovered under `<repo>/drivers/`.
  --build         Stages `drivers/` + `AsiWinDrivers.sln` + `SignAndStage.ps1`
                  into the Parallels Windows 11 ARM64 VM, invokes `MSBuild`
                  (`/p:Platform=ARM64 /p:Configuration=Release`) + `inf2cat` +
                  `signtool` SHA-256 test-signing via `SignAndStage.ps1`, and
                  collects signed `.sys`/`.inf`/`.cat` driver packages into
                  `/Volumes/w11-dev/drivers-build/wdk-signed/`.
"""
from __future__ import annotations

import argparse
import base64
import datetime as dt
import json
import os
import re
import shutil
import subprocess
import sys
import time
import uuid
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
W11_ROOT = Path(os.environ.get("W11_ROOT", str(SCRIPT_DIR.parent.parent)))
W11_DEV = Path(os.environ.get("W11_DEV", "/Volumes/w11-dev"))
DRIVERS_ROOT = W11_ROOT / "drivers"
WIN_AGENT_ROOT = W11_ROOT / "tools" / "win_agent"
SLN_PATH = SCRIPT_DIR / "AsiWinDrivers.sln"
PS1_PATH = SCRIPT_DIR / "SignAndStage.ps1"
SIGNED_OUT_DIR = W11_DEV / "drivers-build" / "wdk-signed"
CHECK_REPORT_PATH = W11_DEV / "drivers-build" / "wdk-parallels-check.json"

SPECIAL_USERMODE_TARGETS = {"asiwinagent": "AsiWinAgent"}
# Kernel driver packages whose INF bundles a companion user-mode DLL project that must be built first
COMPANION_TARGETS = {"applemedia": ["AppleMediaMft"]}
SYNC_IGNORE_NAMES = {"build", "out", "ARM64", "x64", "Debug", "Release", ".vs", "__pycache__"}
SYNC_IGNORE_SUFFIXES = (".dSYM", ".obj", ".o", ".pdb", ".tlog", ".log")

# Standard Visual Studio C++ / WDK .vcxproj Type GUID
VCPROJ_TYPE_GUID = "{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}"
SOLUTION_GUID = "{A51B1000-6041-4D81-B432-28000A510001}"


def discover_vcxproj_projects(drivers_root: Path) -> list[dict[str, Any]]:
    projects: list[dict[str, Any]] = []
    if not drivers_root.is_dir():
        return projects

    for vcxproj in sorted(drivers_root.rglob("*.vcxproj")):
        if "build" in vcxproj.parts or "out" in vcxproj.parts:
            continue
        tree = ET.parse(vcxproj)
        root = tree.getroot()

        def find_tag(tag_name: str) -> str:
            for elem in root.iter():
                if elem.tag.endswith(f"}}{tag_name}") or elem.tag == tag_name:
                    val = (elem.text or "").strip()
                    if val and "$(" not in val:
                        return val
            return ""

        proj_guid = find_tag("ProjectGuid")
        if not proj_guid:
            proj_guid = "{" + str(uuid.uuid5(uuid.NAMESPACE_DNS, str(vcxproj.relative_to(W11_ROOT)))).upper() + "}"
        else:
            proj_guid = proj_guid.upper()
            if not proj_guid.startswith("{"):
                proj_guid = "{" + proj_guid + "}"

        target_name = find_tag("TargetName") or find_tag("RootNamespace") or vcxproj.stem
        toolset = find_tag("PlatformToolset")
        win_sdk = find_tag("WindowsTargetPlatformVersion")
        inf_files = sorted(p.name for p in vcxproj.parent.glob("*.inf"))
        rel_from_sln = os.path.relpath(vcxproj, SCRIPT_DIR).replace("/", "\\")

        projects.append(
            {
                "name": target_name,
                "driver_dir": vcxproj.relative_to(drivers_root).parts[0],
                "vcxproj": str(vcxproj),
                "vcxproj_rel_repo": str(vcxproj.relative_to(W11_ROOT)),
                "vcxproj_rel_sln": rel_from_sln,
                "project_guid": proj_guid,
                "platform_toolset": toolset,
                "windows_target_platform_version": win_sdk,
                "inf_files": inf_files,
            }
        )

    return projects


def render_solution(projects: list[dict[str, Any]]) -> str:
    lines: list[str] = [
        "",
        "Microsoft Visual Studio Solution File, Format Version 12.00",
        "# Visual Studio Version 17",
        "VisualStudioVersion = 17.12.35527.113",
        "MinimumVisualStudioVersion = 10.0.40219.1",
    ]
    for p in projects:
        lines.append(
            f'Project("{VCPROJ_TYPE_GUID}") = "{p["name"]}", "{p["vcxproj_rel_sln"]}", "{p["project_guid"]}"'
        )
        lines.append("EndProject")

    lines.extend(
        [
            "Global",
            "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution",
            "\t\tDebug|ARM64 = Debug|ARM64",
            "\t\tRelease|ARM64 = Release|ARM64",
            "\tEndGlobalSection",
            "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution",
        ]
    )
    for p in projects:
        g = p["project_guid"]
        for cfg in ("Debug", "Release"):
            lines.append(f"\t\t{g}.{cfg}|ARM64.ActiveCfg = {cfg}|ARM64")
            lines.append(f"\t\t{g}.{cfg}|ARM64.Build.0 = {cfg}|ARM64")
            lines.append(f"\t\t{g}.{cfg}|ARM64.Deploy.0 = {cfg}|ARM64")

    lines.extend(
        [
            "\tEndGlobalSection",
            "\tGlobalSection(SolutionProperties) = preSolution",
            "\t\tHideSolutionNode = FALSE",
            "\tEndGlobalSection",
            "\tGlobalSection(ExtensibilityGlobals) = postSolution",
            f"\t\tSolutionGuid = {SOLUTION_GUID}",
            "\tEndGlobalSection",
            "EndGlobal",
            "",
        ]
    )
    return "\r\n".join(lines)


def write_solution(projects: list[dict[str, Any]], sln_path: Path) -> None:
    content = render_solution(projects)
    # Visual Studio expects UTF-8 with BOM and CRLF line endings
    sln_path.write_bytes(b"\xef\xbb\xbf" + content.encode("utf-8"))


def parse_prlctl_info(raw: str) -> list[dict[str, Any]]:
    """Parse `prlctl list -a -i` output into structured VM dicts (strictly read-only)."""
    vms: list[dict[str, Any]] = []
    blocks = re.split(r"(?m)^INFO\s*$", raw)
    for block in blocks:
        block = block.strip()
        if not block or "ID:" not in block:
            continue

        def grab(pattern: str) -> str:
            m = re.search(pattern, block, flags=re.MULTILINE)
            return m.group(1).strip() if m else ""

        vm_id = grab(r"^ID:\s*(.+)$")
        name = grab(r"^Name:\s*(.+)$")
        state = grab(r"^State:\s*(.+)$")
        os_type = grab(r"^OS:\s*(.+)$")
        bios_type = grab(r"^BIOS type:\s*(.+)$")
        guest_tools = grab(r"^GuestTools:\s*(.+)$")
        home = grab(r"^Home:\s*(.+)$")
        cpu_line = grab(r"^\s*cpu\s+(.+)$")
        mem_line = grab(r"^\s*memory\s+(.+)$")
        secure_boot = grab(r"^EFI Secure boot:\s*(.+)$")
        shared_profile_on = bool(re.search(r"^Shared Profile:\s*\(\+\)", block, flags=re.MULTILINE))
        use_documents = grab(r"^\s*Use documents:\s*(.+)$") == "on"
        use_desktop = grab(r"^\s*Use desktop:\s*(.+)$") == "on"
        use_downloads = grab(r"^\s*Use downloads:\s*(.+)$") == "on"
        host_shared_folders = bool(re.search(r"^Host Shared Folders:\s*\(\+\)", block, flags=re.MULTILINE))

        vms.append(
            {
                "id": vm_id,
                "name": name,
                "state": state,
                "os": os_type,
                "bios_type": bios_type,
                "efi_secure_boot": secure_boot,
                "cpu": cpu_line,
                "memory": mem_line,
                "guest_tools": guest_tools,
                "guest_tools_installed": "state=installed" in guest_tools,
                "home": home,
                "shared_profile_enabled": shared_profile_on,
                "shared_profile_folders": {
                    "documents": use_documents,
                    "desktop": use_desktop,
                    "downloads": use_downloads,
                },
                "host_shared_folders_enabled": host_shared_folders,
                "is_win11_arm64": (os_type == "win-11" and "arm64" in bios_type.lower()),
            }
        )
    return vms


def inspect_parallels(vm_selector: str | None = None) -> dict[str, Any]:
    """Strictly read-only Parallels Desktop & VM inspection."""
    prlctl = shutil.which("prlctl")
    if not prlctl:
        return {
            "prlctl_path": None,
            "prlctl_version": None,
            "vms": [],
            "selected_vm": None,
            "error": "prlctl not found on PATH",
        }

    ver_proc = subprocess.run([prlctl, "--version"], capture_output=True, text=True, timeout=15, check=False)
    prlctl_version = (ver_proc.stdout or ver_proc.stderr).strip()

    info_proc = subprocess.run([prlctl, "list", "-a", "-i"], capture_output=True, text=True, timeout=30, check=False)
    if info_proc.returncode != 0:
        return {
            "prlctl_path": prlctl,
            "prlctl_version": prlctl_version,
            "vms": [],
            "selected_vm": None,
            "error": f"prlctl list -a -i failed (rc={info_proc.returncode}): {info_proc.stderr.strip()}",
        }

    vms = parse_prlctl_info(info_proc.stdout)
    selected: dict[str, Any] | None = None
    if vm_selector:
        for vm in vms:
            if vm["name"] == vm_selector or vm["id"] == vm_selector:
                selected = vm
                break
    else:
        for vm in vms:
            if vm["is_win11_arm64"]:
                selected = vm
                break
        if selected is None and vms:
            selected = vms[0]

    return {
        "prlctl_path": prlctl,
        "prlctl_version": prlctl_version,
        "vms": vms,
        "selected_vm": selected,
        "error": None,
    }


def check_sln_sync(projects: list[dict[str, Any]], sln_path: Path) -> dict[str, Any]:
    if not sln_path.is_file():
        return {"exists": False, "in_sync": False, "missing_projects": [p["name"] for p in projects]}
    text = sln_path.read_text(encoding="utf-8-sig")
    missing = [p["name"] for p in projects if p["vcxproj_rel_sln"] not in text]
    return {"exists": True, "in_sync": len(missing) == 0, "missing_projects": missing}


def cmd_check(args: argparse.Namespace) -> int:
    projects = discover_vcxproj_projects(DRIVERS_ROOT)
    sln_status = check_sln_sync(projects, SLN_PATH)
    ps1_exists = PS1_PATH.is_file()
    prl = inspect_parallels(args.vm)
    vm = prl["selected_vm"]

    checks = {
        "prlctl_available": prl["prlctl_path"] is not None,
        "win11_arm64_vm_found": bool(vm and vm["is_win11_arm64"]),
        "guest_tools_installed": bool(vm and vm["guest_tools_installed"]),
        "staging_channel_ready": bool(
            vm and (vm["shared_profile_enabled"] or vm["host_shared_folders_enabled"])
        ),
        "vcxproj_projects_discovered": len(projects) > 0,
        "solution_file_in_sync": sln_status["exists"] and sln_status["in_sync"],
        "sign_and_stage_ps1_present": ps1_exists,
    }
    all_ready_for_build = all(checks.values())

    report = {
        "schema_version": 1,
        "mode": "check-readonly",
        "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "vm_mutated": False,
        "parallels": {
            "prlctl_path": prl["prlctl_path"],
            "prlctl_version": prl["prlctl_version"],
            "selected_vm": vm,
            "vm_count": len(prl["vms"]),
            "error": prl["error"],
        },
        "solution": {
            "path": str(SLN_PATH),
            **sln_status,
        },
        "sign_script": {
            "path": str(PS1_PATH),
            "exists": ps1_exists,
        },
        "output_dir": str(SIGNED_OUT_DIR),
        "projects": projects,
        "checks": checks,
        "ready": all_ready_for_build,
    }

    if W11_DEV.is_dir():
        CHECK_REPORT_PATH.parent.mkdir(parents=True, exist_ok=True)
        CHECK_REPORT_PATH.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print("=== Tier B: Parallels Windows 11 ARM64 WDK 10.0.28000 Check (READ-ONLY) ===")
        print(f"prlctl        : {prl['prlctl_path']} ({prl['prlctl_version']})")
        if vm:
            print(f"Target VM     : {vm['name']} {vm['id']}")
            print(f"VM State      : {vm['state']} (NOT modified by --check)")
            print(f"OS / BIOS     : {vm['os']} / {vm['bios_type']} (SecureBoot={vm['efi_secure_boot']})")
            print(f"Hardware      : {vm['cpu']} | {vm['memory']}")
            print(f"GuestTools    : {vm['guest_tools']}")
            print(
                f"SharedProfile : enabled={vm['shared_profile_enabled']} "
                f"(documents={vm['shared_profile_folders']['documents']}, "
                f"desktop={vm['shared_profile_folders']['desktop']}, "
                f"downloads={vm['shared_profile_folders']['downloads']})"
            )
        else:
            print(f"Target VM     : NOT FOUND ({prl['error']})")

        print(f"Solution      : {SLN_PATH} (exists={sln_status['exists']}, in_sync={sln_status['in_sync']})")
        print(f"Sign Script   : {PS1_PATH} (exists={ps1_exists})")
        print(f"Signed Output : {SIGNED_OUT_DIR}")
        print(f"WDK Projects  : {len(projects)} discovered")
        for p in projects:
            print(
                f"  - {p['name']:14s} | {p['vcxproj_rel_repo']} | "
                f"toolset={p['platform_toolset']} | sdk={p['windows_target_platform_version']} | "
                f"inf={','.join(p['inf_files']) or 'none'}"
            )
        print()
        for k, v in checks.items():
            print(f"  [{'PASS' if v else 'FAIL'}] {k}")
        if W11_DEV.is_dir():
            print(f"\nCheck report  : {CHECK_REPORT_PATH}")
        if vm and vm["state"] != "running":
            print(
                "\nNext step (when ready to build inside Windows 11 ARM64 with WDK 10.0.28000):\n"
                "  1. Start 'Windows 11' in Parallels (or pass --build --start-vm).\n"
                "  2. Run: python3 tools/wdk_build/build_wdk_parallels.py --build"
            )

    return 0 if all_ready_for_build else 1


def cmd_generate_sln(args: argparse.Namespace) -> int:
    projects = discover_vcxproj_projects(DRIVERS_ROOT)
    if not projects:
        print(f"[ERROR] No .vcxproj files found under {DRIVERS_ROOT}", file=sys.stderr)
        return 1
    write_solution(projects, SLN_PATH)
    print(f"[OK] Generated {SLN_PATH} referencing {len(projects)} WDK project(s):")
    for p in projects:
        print(f"  - {p['name']} -> {p['vcxproj_rel_sln']} ({p['project_guid']})")
    return 0


def parse_driver_selection(
    raw_drivers: list[str] | None, projects: list[dict[str, Any]]
) -> dict[str, Any]:
    """Parse repeatable / comma-separated --driver specs into kernel .vcxproj projects + AsiWinAgent flag."""
    if not raw_drivers:
        return {
            "filtered": False,
            "kernel_projects": list(projects),
            "build_agent": False,
            "selected_names": [p["name"] for p in projects],
        }

    tokens: list[str] = []
    seen_tok: set[str] = set()
    for item in raw_drivers:
        for part in str(item).split(","):
            tok = part.strip()
            if tok and tok.lower() not in seen_tok:
                seen_tok.add(tok.lower())
                tokens.append(tok)

    if not tokens:
        return {
            "filtered": False,
            "kernel_projects": list(projects),
            "build_agent": False,
            "selected_names": [p["name"] for p in projects],
        }

    by_key: dict[str, dict[str, Any]] = {}
    for p in projects:
        by_key[p["name"].lower()] = p
        by_key[Path(p["vcxproj"]).stem.lower()] = p
        ddir_key = p["driver_dir"].lower()
        # Prefer kernel INF project when a driver dir also contains a companion DLL project
        if ddir_key not in by_key or p.get("inf_files"):
            by_key[ddir_key] = p

    selected_projects: list[dict[str, Any]] = []
    seen_proj_names: set[str] = set()
    selected_names: list[str] = []
    build_agent = False
    unknown: list[str] = []

    for tok in tokens:
        low = tok.lower()
        if low in SPECIAL_USERMODE_TARGETS:
            build_agent = True
            canon = SPECIAL_USERMODE_TARGETS[low]
            if canon not in selected_names:
                selected_names.append(canon)
        elif low in by_key:
            proj = by_key[low]
            # Auto-prepend companion DLL projects (e.g. AppleMediaMft before AppleMedia)
            for comp_name in COMPANION_TARGETS.get(proj["name"].lower(), []):
                comp_proj = by_key.get(comp_name.lower())
                if comp_proj and comp_proj["name"] not in seen_proj_names:
                    seen_proj_names.add(comp_proj["name"])
                    selected_projects.append(comp_proj)
                    selected_names.append(comp_proj["name"])
            if proj["name"] not in seen_proj_names:
                seen_proj_names.add(proj["name"])
                selected_projects.append(proj)
                selected_names.append(proj["name"])
        else:
            unknown.append(tok)

    if unknown:
        valid = sorted({p["name"] for p in projects} | set(SPECIAL_USERMODE_TARGETS.values()))
        raise ValueError(
            f"Unknown --driver target(s): {', '.join(unknown)}. Valid targets: {', '.join(valid)}"
        )

    return {
        "filtered": True,
        "kernel_projects": selected_projects,
        "build_agent": build_agent,
        "selected_names": selected_names,
    }


def _should_ignore_path(name: str) -> bool:
    if name in SYNC_IGNORE_NAMES:
        return True
    return any(name.endswith(suf) for suf in SYNC_IGNORE_SUFFIXES)


def sync_tree_incremental(src: Path, dst: Path) -> dict[str, int]:
    """Incrementally sync files from `src` to `dst` copying ONLY created/modified files (preserving timestamps)."""
    copied = 0
    unchanged = 0
    removed = 0
    dst.mkdir(parents=True, exist_ok=True)
    expected_rel: set[Path] = set()

    for root, dirs, files in os.walk(src):
        dirs[:] = [d for d in dirs if not _should_ignore_path(d)]
        rel_root = Path(root).relative_to(src)
        target_dir = dst / rel_root
        target_dir.mkdir(parents=True, exist_ok=True)
        for fname in files:
            if _should_ignore_path(fname):
                continue
            s_file = Path(root) / fname
            rel_file = rel_root / fname
            d_file = dst / rel_file
            expected_rel.add(rel_file)
            need_copy = True
            if d_file.is_file():
                s_st = s_file.stat()
                d_st = d_file.stat()
                if s_st.st_size == d_st.st_size and abs(s_st.st_mtime - d_st.st_mtime) < 1e-3:
                    need_copy = False
                elif s_st.st_size == d_st.st_size and s_file.read_bytes() == d_file.read_bytes():
                    need_copy = False
            if need_copy:
                shutil.copy2(s_file, d_file)
                copied += 1
            else:
                unchanged += 1

    # Remove stale files in dst that no longer exist in src (skipping build artifact directories)
    for root, dirs, files in os.walk(dst, topdown=False):
        dirs[:] = [d for d in dirs if d not in SYNC_IGNORE_NAMES]
        rel_root = Path(root).relative_to(dst)
        if any(part in SYNC_IGNORE_NAMES for part in rel_root.parts):
            continue
        for fname in files:
            rel_file = rel_root / fname
            if rel_file not in expected_rel:
                (dst / rel_file).unlink(missing_ok=True)
                removed += 1

    return {"copied": copied, "unchanged": unchanged, "removed": removed}


def build_guest_powershell_command(
    *,
    guest_repo: str,
    guest_out: str,
    configuration: str,
    incremental: bool,
    target_projects_rel: list[str] | None = None,
    build_agent: bool = False,
) -> str:
    """Construct the PowerShell build script executed inside the Parallels Windows 11 ARM64 VM."""
    if not incremental and not target_projects_rel and not build_agent:
        # Full clean build (exact legacy default behavior)
        return (
            f"$ErrorActionPreference='Stop'; "
            f"$local='C:\\AsiWinWdkBuild'; "
            f"if (Test-Path $local) {{ Remove-Item -Recurse -Force $local }}; "
            f"Copy-Item -Recurse -Force '{guest_repo}' \"$local\\repo\"; "
            f"& \"$local\\repo\\tools\\wdk_build\\SignAndStage.ps1\" "
            f"-RepoRoot \"$local\\repo\" "
            f"-SolutionPath \"$local\\repo\\tools\\wdk_build\\AsiWinDrivers.sln\" "
            f"-OutDir \"$local\\wdk-signed\" "
            f"-Configuration '{configuration}' -Platform 'ARM64'; "
            f"Copy-Item -Recurse -Force \"$local\\wdk-signed\\*\" '{guest_out}\\'"
        )

    # Incremental / single-driver mode: reuse persistent C:\AsiWinWdkBuild & sync only changed files
    ps_parts = [
        "$ErrorActionPreference='Stop'",
        "$local='C:\\AsiWinWdkBuild'",
        "New-Item -ItemType Directory -Force -Path \"$local\\repo\", \"$local\\wdk-signed\" | Out-Null",
        # robocopy exit codes 0..7 indicate success (1=copied, 2=extra, 4=mismatch); >=8 is error
        f"& robocopy '{guest_repo}' \"$local\\repo\" /E /FFT /R:1 /W:1 /NP /NFL /NDL /NJH /NJS "
        "/XD ARM64 x64 Debug Release .vs build out | Out-Null",
        "if ($LASTEXITCODE -ge 8) { throw \"robocopy sync failed with exit code $LASTEXITCODE\" }",
    ]

    sign_cmd = (
        "& \"$local\\repo\\tools\\wdk_build\\SignAndStage.ps1\" "
        "-RepoRoot \"$local\\repo\" "
        "-SolutionPath \"$local\\repo\\tools\\wdk_build\\AsiWinDrivers.sln\" "
        "-OutDir \"$local\\wdk-signed\" "
        f"-Configuration '{configuration}' -Platform 'ARM64' -MergeManifest"
    )
    if target_projects_rel:
        win_rels = [rel.replace("/", "\\") for rel in target_projects_rel]
        quoted = ",".join(f"'{p}'" for p in win_rels)
        sign_cmd += f" -TargetProjects @({quoted})"
    if build_agent:
        sign_cmd += " -BuildAgent"

    ps_parts.append(sign_cmd)
    ps_parts.append(f"Copy-Item -Recurse -Force \"$local\\wdk-signed\\*\" '{guest_out}\\'")
    return "; ".join(ps_parts)


def cmd_build(args: argparse.Namespace) -> int:
    t_start = time.monotonic()
    prl = inspect_parallels(args.vm)
    vm = prl["selected_vm"]
    prlctl = prl["prlctl_path"]
    if not prlctl or not vm:
        print(f"[ERROR] Parallels Windows 11 ARM64 VM unavailable: {prl['error']}", file=sys.stderr)
        return 1

    if vm["state"] != "running":
        if not args.start_vm:
            print(
                f"[ERROR] VM '{vm['name']}' is currently '{vm['state']}'. "
                "Start the VM first or re-run with --build --start-vm.",
                file=sys.stderr,
            )
            return 1
        print(f"[AsiWin-WDK] Starting VM '{vm['name']}' ({vm['id']})...")
        subprocess.run([prlctl, "start", vm["id"]], check=True)
        # Wait up to 90s for GuestTools command execution to come online
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            probe = subprocess.run(
                [prlctl, "exec", vm["id"], "cmd.exe", "/c", "echo", "READY"],
                capture_output=True,
                text=True,
                timeout=15,
                check=False,
            )
            if probe.returncode == 0 and "READY" in probe.stdout:
                break
            time.sleep(3)
        else:
            print("[ERROR] Timed out waiting for Parallels GuestTools in Windows 11 VM.", file=sys.stderr)
            return 1

    projects = discover_vcxproj_projects(DRIVERS_ROOT)
    if not projects:
        print(f"[ERROR] No .vcxproj projects found under {DRIVERS_ROOT}", file=sys.stderr)
        return 1

    try:
        selection = parse_driver_selection(args.driver, projects)
    except ValueError as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 1

    use_incremental = bool(args.incremental or selection["filtered"])
    if not selection["filtered"]:
        write_solution(projects, SLN_PATH)

    # Stage into host ~/Documents/AsiWinWdkStage (auto-mounted inside Windows via Shared Profile)
    stage_host = Path(args.stage_dir).expanduser().resolve()
    stage_repo = stage_host / "repo"
    stage_out = stage_host / "wdk-signed"

    if not use_incremental:
        if stage_host.exists():
            shutil.rmtree(stage_host)
        (stage_repo / "tools" / "wdk_build").mkdir(parents=True, exist_ok=True)
        stage_out.mkdir(parents=True, exist_ok=True)
        print(f"[AsiWin-WDK] Full clean staging of drivers/ + WDK build scripts into {stage_host}...")
        shutil.copytree(
            DRIVERS_ROOT,
            stage_repo / "drivers",
            ignore=shutil.ignore_patterns("build", "out", "*.dSYM", "*.obj", "*.o"),
        )
        shutil.copy2(SLN_PATH, stage_repo / "tools" / "wdk_build" / SLN_PATH.name)
        shutil.copy2(PS1_PATH, stage_repo / "tools" / "wdk_build" / PS1_PATH.name)
        if WIN_AGENT_ROOT.is_dir():
            shutil.copytree(
                WIN_AGENT_ROOT,
                stage_repo / "tools" / "win_agent",
                ignore=shutil.ignore_patterns("build", "out", "*.obj", "*.o"),
                dirs_exist_ok=True,
            )
    else:
        (stage_repo / "tools" / "wdk_build").mkdir(parents=True, exist_ok=True)
        stage_out.mkdir(parents=True, exist_ok=True)
        sync_stats = {"copied": 0, "unchanged": 0, "removed": 0}
        if selection["filtered"]:
            # Sync only the selected driver directories (+ AsiWinAgent if requested)
            synced_dirs: set[str] = set()
            for proj in selection["kernel_projects"]:
                ddir = proj["driver_dir"]
                if ddir not in synced_dirs:
                    synced_dirs.add(ddir)
                    st = sync_tree_incremental(DRIVERS_ROOT / ddir, stage_repo / "drivers" / ddir)
                    for k in sync_stats:
                        sync_stats[k] += st[k]
        else:
            sync_stats = sync_tree_incremental(DRIVERS_ROOT, stage_repo / "drivers")

        if selection["build_agent"] and WIN_AGENT_ROOT.is_dir():
            st_ag = sync_tree_incremental(WIN_AGENT_ROOT, stage_repo / "tools" / "win_agent")
            for k in sync_stats:
                sync_stats[k] += st_ag[k]

        if SLN_PATH.is_file():
            shutil.copy2(SLN_PATH, stage_repo / "tools" / "wdk_build" / SLN_PATH.name)
        shutil.copy2(PS1_PATH, stage_repo / "tools" / "wdk_build" / PS1_PATH.name)
        if WIN_AGENT_ROOT.is_dir() and not selection["build_agent"]:
            shutil.copytree(
                WIN_AGENT_ROOT,
                stage_repo / "tools" / "win_agent",
                ignore=shutil.ignore_patterns("build", "out", "*.obj", "*.o"),
                dirs_exist_ok=True,
            )
        print(
            f"[AsiWin-WDK] Incremental sync for [{', '.join(selection['selected_names'])}]: "
            f"copied={sync_stats['copied']}, unchanged={sync_stats['unchanged']}, removed={sync_stats['removed']}"
        )

    # Map ~/Documents/<subpath> to guest path \\Mac\Home\Documents\<subpath>
    home_dir = Path.home().resolve()
    try:
        rel_from_home = stage_host.relative_to(home_dir).as_posix().replace("/", "\\")
        guest_stage = f"\\\\Mac\\Home\\{rel_from_home}"
    except ValueError:
        guest_stage = args.guest_stage_path
        if not guest_stage:
            print(
                "[ERROR] --stage-dir must be inside $HOME (e.g. ~/Documents/AsiWinWdkStage) "
                "or specify --guest-stage-path.",
                file=sys.stderr,
            )
            return 1

    guest_repo = f"{guest_stage}\\repo"
    guest_out = f"{guest_stage}\\wdk-signed"

    target_projects_rel = (
        [p["vcxproj_rel_repo"] for p in selection["kernel_projects"]]
        if selection["filtered"]
        else None
    )
    guest_cmd = build_guest_powershell_command(
        guest_repo=guest_repo,
        guest_out=guest_out,
        configuration=args.configuration,
        incremental=use_incremental,
        target_projects_rel=target_projects_rel,
        build_agent=selection["build_agent"],
    )
    encoded_cmd = base64.b64encode(guest_cmd.encode("utf-16le")).decode("ascii")

    mode_desc = (
        f"incremental [{', '.join(selection['selected_names'])}]"
        if use_incremental
        else "full clean solution"
    )
    print(f"[AsiWin-WDK] Executing {mode_desc} WDK build inside VM '{vm['name']}'...")
    exec_proc = subprocess.run(
        [
            prlctl,
            "exec",
            vm["id"],
            "powershell.exe",
            "-NoProfile",
            "-ExecutionPolicy",
            "Bypass",
            "-EncodedCommand",
            encoded_cmd,
        ],
        check=False,
    )
    if exec_proc.returncode != 0:
        print(f"[ERROR] Guest WDK build failed with exit code {exec_proc.returncode}", file=sys.stderr)
        return exec_proc.returncode

    out_dir = Path(args.out_dir).expanduser().resolve() if args.out_dir else SIGNED_OUT_DIR
    out_dir.mkdir(parents=True, exist_ok=True)
    host_manifest_p = out_dir / "wdk_build_manifest.json"
    prev_host_manifest: dict[str, Any] | None = None
    if use_incremental and host_manifest_p.is_file():
        try:
            prev_host_manifest = json.loads(host_manifest_p.read_text(encoding="utf-8-sig"))
        except Exception:
            prev_host_manifest = None

    selected_dir_names = {p["name"] for p in selection["kernel_projects"]}
    if selection["build_agent"]:
        selected_dir_names.add("AsiWinAgent")

    for item in stage_out.iterdir():
        if selection["filtered"] and item.is_dir() and item.name not in selected_dir_names:
            # Do not overwrite unrelated already-signed packages in filtered incremental mode
            continue
        dst = out_dir / item.name
        if dst.exists():
            if dst.is_dir():
                shutil.rmtree(dst)
            else:
                dst.unlink()
        if item.is_dir():
            shutil.copytree(item, dst)
        else:
            shutil.copy2(item, dst)

    if use_incremental and prev_host_manifest is not None and host_manifest_p.is_file():
        # Preserve all previously signed host packages and merge newly built ones cleanly
        new_manifest = json.loads(host_manifest_p.read_text(encoding="utf-8-sig"))
        merged_pkgs: dict[str, dict[str, Any]] = {}
        for pkg in prev_host_manifest.get("packages", []):
            t = pkg.get("target_name")
            if t:
                merged_pkgs[t] = pkg
        for pkg in new_manifest.get("packages", []):
            t = pkg.get("target_name")
            if t and (not selection["filtered"] or t in selected_dir_names):
                merged_pkgs[t] = pkg
        new_manifest["packages"] = list(merged_pkgs.values())
        new_manifest["package_count"] = len(new_manifest["packages"])
        host_manifest_p.write_text(json.dumps(new_manifest, indent=4) + "\n", encoding="utf-8")

    enrich_wdk_manifest(out_dir)
    elapsed = time.monotonic() - t_start
    print(f"[PASS] Collected signed WDK ARM64 artifacts into {out_dir} in {elapsed:.1f}s")
    return 0


def enrich_wdk_manifest(signed_dir: Path) -> None:
    """Strip UTF-8 BOM and enrich wdk_build_manifest.json with INF DriverVer/SHA-256 and AppleAgxVkIcd."""
    import hashlib
    import re

    manifest_p = signed_dir / "wdk_build_manifest.json"
    if not manifest_p.is_file():
        return
    manifest = json.loads(manifest_p.read_text(encoding="utf-8-sig"))

    # Enrich each kernel driver package with driver_ver and inf_sha256 from its staged INF
    for pkg in manifest.get("packages", []):
        t = pkg.get("target_name", "")
        inf_list = pkg.get("inf_files", [])
        if not t or not inf_list:
            continue
        primary_inf = f"{t}.inf" if f"{t}.inf" in inf_list else inf_list[0]
        inf_p = signed_dir / t / primary_inf
        if inf_p.is_file():
            raw = inf_p.read_bytes()
            pkg["inf_sha256"] = hashlib.sha256(raw).hexdigest()
            m_dv = re.search(r"DriverVer\s*=\s*([^\r\n;]+)", raw.decode("utf-8", errors="replace"))
            if m_dv:
                pkg["driver_ver"] = m_dv.group(1).strip()

    # Preserve/refresh usermode components (AppleAgxVkIcd + AsiWinAgent)
    usermode_components: list[dict[str, Any]] = []
    icd_dir = signed_dir / "AppleAgxVk"
    icd_dll = icd_dir / "AppleAgxVkIcd.dll"
    icd_json = icd_dir / "apple_agx_icd.json"
    if icd_dll.is_file() and icd_json.is_file():
        dll_bytes = icd_dll.read_bytes()
        json_bytes = icd_json.read_bytes()
        req_exports = [
            "vk_icdNegotiateLoaderICDInterfaceVersion",
            "vk_icdGetInstanceProcAddr",
            "vk_icdGetPhysicalDeviceProcAddr",
            "vk_icdEnumerateAdapterPhysicalDevices",
        ]
        found_exports = [sym for sym in req_exports if sym.encode("ascii") in dll_bytes]
        usermode_components.append(
            {
                "target_name": "AppleAgxVkIcd",
                "package_dir": str(icd_dir),
                "dll_file": "AppleAgxVkIcd.dll",
                "dll_bytes": len(dll_bytes),
                "dll_sha256": hashlib.sha256(dll_bytes).hexdigest(),
                "icd_json_file": "apple_agx_icd.json",
                "icd_json_sha256": hashlib.sha256(json_bytes).hexdigest(),
                "exports": found_exports,
                "signed": True,
                "cert_sha1": manifest.get("cert_thumbprint", ""),
            }
        )

    agent_dir = signed_dir / "AsiWinAgent"
    agent_exe = agent_dir / "AsiWinAgent.exe"
    if agent_exe.is_file():
        exe_bytes = agent_exe.read_bytes()
        usermode_components.append(
            {
                "target_name": "AsiWinAgent",
                "package_dir": str(agent_dir),
                "exe_file": "AsiWinAgent.exe",
                "exe_bytes": len(exe_bytes),
                "exe_sha256": hashlib.sha256(exe_bytes).hexdigest(),
                "signed": True,
                "cert_sha1": manifest.get("cert_thumbprint", ""),
            }
        )

    mft_dir = signed_dir / "AppleMedia"
    mft_dll = mft_dir / "AppleMediaMft.dll"
    if mft_dll.is_file():
        mft_bytes = mft_dll.read_bytes()
        mft_req_exports = [
            "DllCanUnloadNow",
            "DllGetClassObject",
            "DllRegisterServer",
            "DllUnregisterServer",
        ]
        mft_found_exports = [sym for sym in mft_req_exports if sym.encode("ascii") in mft_bytes]
        usermode_components.append(
            {
                "target_name": "AppleMediaMft",
                "package_dir": str(mft_dir),
                "dll_file": "AppleMediaMft.dll",
                "dll_bytes": len(mft_bytes),
                "dll_sha256": hashlib.sha256(mft_bytes).hexdigest(),
                "exports": mft_found_exports,
                "signed": True,
                "cert_sha1": manifest.get("cert_thumbprint", ""),
            }
        )

    if usermode_components:
        manifest["usermode_components"] = usermode_components

    manifest_p.write_text(json.dumps(manifest, indent=4) + "\n", encoding="utf-8")


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Tier B: Automated Parallels Windows 11 ARM64 WDK 10.0.28000 Builder & Test-Signer."
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--check",
        action="store_true",
        help="Strictly read-only inspection of Parallels VM & WDK project readiness.",
    )
    mode.add_argument(
        "--generate-sln",
        action="store_true",
        help="Generate/update AsiWinDrivers.sln from all drivers/*/win/*.vcxproj files.",
    )
    mode.add_argument(
        "--build",
        action="store_true",
        help="Stage drivers into Parallels Windows 11 VM, run MSBuild + inf2cat + signtool, collect signed packages.",
    )
    parser.add_argument("--vm", default=None, help="Optional Parallels VM name or UUID override.")
    parser.add_argument("--json", action="store_true", help="Emit JSON output in --check mode.")
    parser.add_argument("--configuration", default="Release", choices=["Debug", "Release"])
    parser.add_argument("--start-vm", action="store_true", help="Allow --build to start a stopped VM.")
    parser.add_argument(
        "--driver",
        action="append",
        default=None,
        help=(
            "Target driver(s) to build incrementally (repeatable or comma-separated, e.g. "
            "--driver AppleAns,ApplePower or --driver AsiWinAgent). Default: full clean build of all drivers."
        ),
    )
    parser.add_argument(
        "--incremental",
        action="store_true",
        help="Reuse persistent C:\\AsiWinWdkBuild in Parallels VM and sync only changed files (~10s rebuild).",
    )
    parser.add_argument(
        "--stage-dir",
        default=str(Path.home() / "Documents" / "AsiWinWdkStage"),
        help="Host staging directory shared into Parallels guest (default: ~/Documents/AsiWinWdkStage).",
    )
    parser.add_argument(
        "--guest-stage-path",
        default=None,
        help="Optional explicit Windows UNC/drive path corresponding to --stage-dir.",
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help="Optional host output directory for signed WDK artifacts (default: /Volumes/w11-dev/drivers-build/wdk-signed).",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.generate_sln:
        return cmd_generate_sln(args)
    if args.check:
        return cmd_check(args)
    if args.build:
        return cmd_build(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

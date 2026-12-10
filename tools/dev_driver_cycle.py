#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
AsiWin Rapid Driver Development Cycle Orchestrator (`tools/dev_driver_cycle.py`).

End-to-end automated pipeline for sub-minute driver iteration on live Windows 11 ARM64:
  1. unit-test     : Run local Clang ASan/UBSan host unit tests (`make -C drivers/<dir> test`)
  2. wdk-build     : 10-second incremental single-driver ARM64 WDK build + SHA-256 test-sign
  3. vlink-upload  : Upload signed `.sys`/`.inf`/`.cat` (or `AsiWinAgent.exe`) over VLink with CRC-32 check
  4. deploy        : Either live `hotswap` (`pnputil /add-driver /install`) OR 1-shot Differencing VHDX
                     (`diskpart` diff VHDX + `dism /Add-Driver` + `bcdedit /bootsequence` + clean reboot)
  5. asiwin-diag   : Run `asiwin_diag.exe --all` + `pnputil /enum-devices /problem` over VLink
  6. auto-rollback : On deploy/diag failure, automatically remove newly installed OEM INF and/or clear
                     `bootsequence` and reboot back into brick-proof Golden `{default}` OS!

Usage:
  python3 tools/dev_driver_cycle.py --driver ApplePower
  python3 tools/dev_driver_cycle.py --driver AppleAns --mode vhdx
  python3 tools/dev_driver_cycle.py --driver AppleAgx,AppleAudio --mode hotswap --dry-run
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable

W11_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = W11_ROOT / "tools"
BRINGUP_DIR = W11_ROOT / "bringup"
DRIVERS_ROOT = W11_ROOT / "drivers"
WDK_BUILDER = TOOLS_DIR / "wdk_build" / "build_wdk_parallels.py"
DEFAULT_SIGNED_ROOT = Path("/Volumes/w11-dev/drivers-build/wdk-signed")

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import asiwin_win_ctl as vlink_ctl  # noqa: E402

DEFAULT_VLINK_DEV = vlink_ctl.DEFAULT_VLINK_DEV
DEFAULT_PROXY_DEV = vlink_ctl.discover_usbmodem_dev(
    "ASIWIN_M1N1_DEV", "1", "/dev/cu.usbmodemASIWIN0001"
)

# Canonical mapping from driver target name -> (driver_dir_name, is_boot_critical)
DRIVER_CATALOG: dict[str, tuple[str | None, bool]] = {
    "appleans": ("apple-ans", True),
    "appleinput": ("apple-input", False),
    "applepower": ("apple-power", False),
    "applexhci": ("apple-xhci", False),
    "appleaudio": ("apple-audio", False),
    "applewlanbt": ("apple-wlan-bt", False),
    "applebt": ("apple-wlan-bt", False),
    "appleagx": ("apple-agx", False),
    "appleagxwddm": ("apple-agx-wddm", False),
    "appleagxvkicd": ("apple-agx-vk", False),
    "applecamera": ("apple-camera", False),
    "appleane": ("apple-ane", False),
    "applemedia": ("apple-media", False),
    "asiwinagent": (None, False),
}

CANONICAL_NAMES: dict[str, str] = {
    "appleans": "AppleAns",
    "apple-ans": "AppleAns",
    "appleinput": "AppleInput",
    "apple-input": "AppleInput",
    "applepower": "ApplePower",
    "apple-power": "ApplePower",
    "applexhci": "AppleXhci",
    "apple-xhci": "AppleXhci",
    "appleaudio": "AppleAudio",
    "apple-audio": "AppleAudio",
    "applewlanbt": "AppleWlanBt",
    "apple-wlan-bt": "AppleWlanBt",
    "applebt": "AppleBt",
    "apple-bt": "AppleBt",
    "appleagx": "AppleAgx",
    "apple-agx": "AppleAgx",
    "appleagxwddm": "AppleAgxWddm",
    "apple-agx-wddm": "AppleAgxWddm",
    "appleagxvkicd": "AppleAgxVkIcd",
    "apple-agx-vk": "AppleAgxVkIcd",
    "applecamera": "AppleCamera",
    "apple-camera": "AppleCamera",
    "appleane": "AppleAne",
    "apple-ane": "AppleAne",
    "applemedia": "AppleMedia",
    "apple-media": "AppleMedia",
    "asiwinagent": "AsiWinAgent",
    "asiwin-agent": "AsiWinAgent",
}

# Hardware profiles using 30-bit x2r10g10b10 panels (require --hw30 in m2_win_inspect.py)
HW30_PROFILES: frozenset[str] = frozenset(
    {
        "mac16_1",
        "mac16_5",
        "mac16_6",
        "mac16_7",
        "mac16_8",
        "mac16_12",
        "mac16_13",
        "j715",
        "t8132",
        "t6040",
        "t6041",
    }
)


def normalize_profile(profile: str | None) -> str | None:
    """Normalize a Mac model / SoC profile string (e.g. 'Mac16,13' -> 'mac16_13')."""
    if profile is None:
        return None
    s = str(profile).strip()
    if not s:
        return None
    norm = re.sub(r"[^a-z0-9]+", "_", s.lower()).strip("_")
    return norm or None


def is_hw30_profile(profile: str | None) -> bool:
    """Return True if the normalized profile uses 30-bit x2r10g10b10 hardware framebuffer."""
    norm = normalize_profile(profile)
    return bool(norm and norm in HW30_PROFILES)


def normalize_driver_list(raw_drivers: list[str]) -> list[str]:
    """Parse repeatable / comma-separated driver names into canonical target names."""
    out: list[str] = []
    seen: set[str] = set()
    unknown: list[str] = []
    for item in raw_drivers:
        for part in str(item).split(","):
            tok = part.strip()
            if not tok:
                continue
            canon = CANONICAL_NAMES.get(tok.lower())
            if not canon:
                unknown.append(tok)
                continue
            if canon not in seen:
                seen.add(canon)
                out.append(canon)
    if unknown:
        valid = sorted(set(CANONICAL_NAMES.values()))
        raise ValueError(f"Unknown driver(s): {', '.join(unknown)}. Valid: {', '.join(valid)}")
    if not out:
        raise ValueError("At least one --driver must be specified")
    return out


def resolve_deploy_mode(requested_mode: str, drivers: list[str]) -> str:
    """Resolve 'auto' -> 'vhdx' if any boot-critical driver (e.g. AppleAns) is included, else 'hotswap'."""
    if requested_mode in ("hotswap", "vhdx"):
        return requested_mode
    for drv in drivers:
        _, boot_critical = DRIVER_CATALOG[drv.lower()]
        if boot_critical:
            return "vhdx"
    return "hotswap"


def parse_pnputil_oem_infs(output: str) -> set[str]:
    """Extract published OEM INF filenames (e.g. oem14.inf) from pnputil output."""
    return {m.group(1).lower() for m in re.finditer(r"\b(oem\d+\.inf)\b", output, re.IGNORECASE)}


def parse_diag_verdict(diag_output: str, diag_rc: int, problem_output: str) -> dict[str, Any]:
    """Evaluate asiwin_diag + pnputil /enum-devices /problem output."""
    problem_matches = re.findall(r"Problem Code:\s*(0x[0-9a-fA-F]+|\d+)", problem_output, re.IGNORECASE)
    fail_lines = [
        ln.strip()
        for ln in diag_output.splitlines()
        if re.search(r"\[FAIL\]|ERROR:|BUGCHECK", ln, re.IGNORECASE)
    ]
    passed = (diag_rc == 0) and (len(fail_lines) == 0)
    return {
        "ok": passed,
        "diag_exit_code": diag_rc,
        "fail_lines": fail_lines[:20],
        "problem_codes": problem_matches,
    }


def _default_cmd_runner(cmd: list[str], cwd: Path | None = None) -> tuple[int, str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    return proc.returncode, proc.stdout or ""


class DriverCycleOrchestrator:
    """Executes the 6-stage rapid driver iteration cycle with automatic rollback on failure."""

    def __init__(
        self,
        *,
        drivers: list[str],
        mode: str = "auto",
        vlink_dev: str = DEFAULT_VLINK_DEV,
        proxy_dev: str = DEFAULT_PROXY_DEV,
        profile: str | None = None,
        soc: str | None = None,
        signed_root: Path = DEFAULT_SIGNED_ROOT,
        stage_dir: str = "C:\\AsiWinStage",
        parent_vhdx: str = "C:\\AsiWin\\golden.vhdx",
        diff_vhdx: str = "C:\\AsiWin\\test_diff.vhdx",
        bcd_guid: str | None = None,
        diag_exe: str = "C:\\AsiWin\\asiwin_diag.exe",
        diag_timeout: float = 90.0,
        boot_timeout: float = 120.0,
        start_vm: bool = False,
        skip_unit_tests: bool = False,
        skip_build: bool = False,
        skip_upload: bool = False,
        auto_rollback: bool = True,
        dry_run: bool = False,
        cmd_runner: Callable[[list[str], Path | None], tuple[int, str]] | None = None,
        client_factory: Callable[[str], Any] | None = None,
        sleep_fn: Callable[[float], None] = time.sleep,
    ):
        self.drivers = normalize_driver_list(drivers)
        self.mode = resolve_deploy_mode(mode, self.drivers)
        self.vlink_dev = vlink_dev
        self.proxy_dev = proxy_dev
        self.profile = normalize_profile(profile or soc)
        self.signed_root = Path(signed_root)
        self.stage_dir = stage_dir.rstrip("\\")
        self.parent_vhdx = parent_vhdx
        self.diff_vhdx = diff_vhdx
        self.bcd_guid = bcd_guid
        self.diag_exe = diag_exe
        self.diag_timeout = diag_timeout
        self.boot_timeout = boot_timeout
        self.start_vm = start_vm
        self.skip_unit_tests = skip_unit_tests
        self.skip_build = skip_build
        self.skip_upload = skip_upload
        self.auto_rollback = auto_rollback
        self.dry_run = dry_run
        self._run_cmd = cmd_runner or _default_cmd_runner
        self._client_factory = client_factory
        self._sleep = sleep_fn
        self._installed_oem_infs: list[str] = []
        self._armed_bootsequence = False

    def _open_client(self) -> tuple[Any, Any]:
        if self._client_factory is not None:
            ctl = self._client_factory(self.vlink_dev)
            return None, ctl
        tr = vlink_ctl.SerialVLinkTransport(self.vlink_dev)
        return tr, vlink_ctl.VLinkClient(tr)

    def _close_transport(self, tr: Any) -> None:
        if tr is not None and hasattr(tr, "close"):
            tr.close()

    def stage_unit_tests(self) -> dict[str, Any]:
        if self.skip_unit_tests:
            return {"stage": "unit-test", "status": "skipped", "results": []}
        results = []
        for drv in self.drivers:
            ddir, _ = DRIVER_CATALOG[drv.lower()]
            if ddir is None:
                cmd = [sys.executable, "-m", "pytest", str(TOOLS_DIR / "test_vlink_and_tooling.py"), "-q"]
                cwd = W11_ROOT
            else:
                drv_path = DRIVERS_ROOT / ddir
                if not (drv_path / "Makefile").is_file():
                    results.append({"driver": drv, "status": "skipped-no-makefile"})
                    continue
                cmd = ["make", "-C", str(drv_path), "test"]
                cwd = W11_ROOT
            if self.dry_run:
                results.append({"driver": drv, "status": "dry-run", "cmd": cmd})
                continue
            rc, out = self._run_cmd(cmd, cwd)
            results.append({"driver": drv, "exit_code": rc, "cmd": cmd, "output_tail": out[-800:]})
            if rc != 0:
                return {"stage": "unit-test", "status": "failed", "results": results}
        return {"stage": "unit-test", "status": "passed", "results": results}

    def stage_wdk_build(self) -> dict[str, Any]:
        if self.skip_build:
            return {"stage": "wdk-build", "status": "skipped"}
        cmd = [
            sys.executable,
            str(WDK_BUILDER),
            "--build",
            "--incremental",
            "--driver",
            ",".join(self.drivers),
        ]
        if self.start_vm:
            cmd.append("--start-vm")
        if self.dry_run:
            return {"stage": "wdk-build", "status": "dry-run", "cmd": cmd}
        t0 = time.monotonic()
        rc, out = self._run_cmd(cmd, W11_ROOT)
        elapsed = round(time.monotonic() - t0, 2)
        return {
            "stage": "wdk-build",
            "status": "passed" if rc == 0 else "failed",
            "exit_code": rc,
            "elapsed_s": elapsed,
            "cmd": cmd,
            "output_tail": out[-1200:],
        }

    def stage_vlink_upload(self, ctl: Any) -> dict[str, Any]:
        if self.skip_upload:
            return {"stage": "vlink-upload", "status": "skipped", "uploaded": []}
        if self.dry_run:
            return {
                "stage": "vlink-upload",
                "status": "dry-run",
                "targets": [f"{self.stage_dir}\\{d}" for d in self.drivers],
            }
        ping_info = ctl.ping(timeout_s=5.0)
        uploaded: list[dict[str, Any]] = []
        for drv in self.drivers:
            pkg_dir = self.signed_root / drv
            if not pkg_dir.is_dir():
                return {
                    "stage": "vlink-upload",
                    "status": "failed",
                    "error": f"Signed package directory missing: {pkg_dir}",
                    "uploaded": uploaded,
                }
            for f in sorted(pkg_dir.iterdir()):
                if not f.is_file():
                    continue
                if f.suffix.lower() not in (".sys", ".inf", ".cat", ".exe", ".dll", ".json"):
                    continue
                rpath = f"{self.stage_dir}\\{drv}\\{f.name}"
                res = ctl.upload_file(f, rpath)
                uploaded.append({"driver": drv, "file": f.name, **res})
        return {
            "stage": "vlink-upload",
            "status": "passed",
            "host": ping_info,
            "uploaded": uploaded,
        }

    def stage_deploy(self, ctl: Any) -> dict[str, Any]:
        if self.dry_run:
            return {"stage": "deploy", "mode": self.mode, "status": "dry-run"}

        if self.mode == "hotswap":
            pre_enum = ctl.exec("pnputil /enum-drivers", timeout_ms=30000)
            before_oems = parse_pnputil_oem_infs(pre_enum["output"])
            steps = []
            for drv in self.drivers:
                if drv == "AsiWinAgent":
                    cmd = f'copy /y "{self.stage_dir}\\AsiWinAgent\\AsiWinAgent.exe" "C:\\AsiWin\\AsiWinAgent.exe"'
                    res = ctl.exec(cmd, timeout_ms=30000)
                    steps.append({"driver": drv, "cmd": cmd, "exit_code": res["exit_code"], "output": res["output"]})
                    if res["exit_code"] != 0:
                        return {"stage": "deploy", "mode": "hotswap", "status": "failed", "steps": steps}
                    continue

                inf_path = f"{self.stage_dir}\\{drv}\\{drv}.inf"
                cmd = f'pnputil /add-driver "{inf_path}" /install'
                res = ctl.exec(cmd, timeout_ms=90000)
                steps.append({"driver": drv, "cmd": cmd, "exit_code": res["exit_code"], "output": res["output"]})
                # Record newly published OEM INFs for rollback
                after_oems = parse_pnputil_oem_infs(res["output"])
                for oem in sorted(after_oems - before_oems):
                    if oem not in self._installed_oem_infs:
                        self._installed_oem_infs.append(oem)
                if res["exit_code"] not in (0, 3010):
                    return {"stage": "deploy", "mode": "hotswap", "status": "failed", "steps": steps}

            post_enum = ctl.exec("pnputil /enum-drivers", timeout_ms=30000)
            for oem in sorted(parse_pnputil_oem_infs(post_enum["output"]) - before_oems):
                if oem not in self._installed_oem_infs:
                    self._installed_oem_infs.append(oem)
            return {
                "stage": "deploy",
                "mode": "hotswap",
                "status": "passed",
                "installed_oem_infs": list(self._installed_oem_infs),
                "steps": steps,
            }

        # mode == "vhdx": 1-shot Differencing VHDX offline injection + bootsequence + reboot
        cmds = vlink_ctl.build_test_vhdx_commands(
            parent_vhdx=self.parent_vhdx,
            diff_vhdx=self.diff_vhdx,
            bcd_guid=self.bcd_guid,
            stage_driver_dir=self.stage_dir,
        )
        steps = []
        for cmd in cmds:
            res = ctl.exec(cmd, timeout_ms=120000)
            steps.append({"cmd": cmd, "exit_code": res["exit_code"], "output": res["output"]})
            if res["exit_code"] != 0:
                return {"stage": "deploy", "mode": "vhdx", "status": "failed", "steps": steps}
        self._armed_bootsequence = True
        ctl.reboot(force=True, delay_sec=1)

        # Wait for rebooted 1-shot VHDX Windows to bring AsiWinAgent back online
        deadline = time.monotonic() + self.boot_timeout
        self._sleep(min(2.0, self.boot_timeout / 10.0))
        while time.monotonic() < deadline:
            try:
                info = ctl.ping(timeout_s=3.0)
                return {
                    "stage": "deploy",
                    "mode": "vhdx",
                    "status": "passed",
                    "post_reboot_ping": info,
                    "steps": steps,
                }
            except Exception:
                self._sleep(2.0)

        triage = self._attempt_crash_triage()
        return {
            "stage": "deploy",
            "mode": "vhdx",
            "status": "failed",
            "error": f"Timed out after {self.boot_timeout}s waiting for VLink after 1-shot VHDX reboot",
            "crash_triage": triage,
            "steps": steps,
        }

    def _attempt_crash_triage(self) -> dict[str, Any] | None:
        inspect_py = BRINGUP_DIR / "m2_win_inspect.py"
        if not inspect_py.is_file():
            return None
        cmd = [
            sys.executable,
            str(inspect_py),
            "--dev",
            self.proxy_dev,
            "--crash-triage",
            "--all-cpus",
            "--json",
            "--no-fb",
        ]
        if self.profile:
            cmd.extend(["--profile", self.profile])
            if is_hw30_profile(self.profile):
                cmd.append("--hw30")
        rc, out = self._run_cmd(cmd, W11_ROOT)
        try:
            return json.loads(out)
        except Exception:
            return {"exit_code": rc, "raw_output": out[-1000:]}

    def stage_diag(self, ctl: Any) -> dict[str, Any]:
        if self.dry_run:
            return {"stage": "asiwin-diag", "status": "dry-run"}
        diag_res = ctl.exec(f'"{self.diag_exe}" --all', timeout_ms=int(self.diag_timeout * 1000))
        prob_res = ctl.exec("pnputil /enum-devices /problem", timeout_ms=30000)
        verdict = parse_diag_verdict(diag_res["output"], diag_res["exit_code"], prob_res["output"])
        return {
            "stage": "asiwin-diag",
            "status": "passed" if verdict["ok"] else "failed",
            **verdict,
            "diag_output_tail": diag_res["output"][-1200:],
            "problem_devices_output": prob_res["output"][-800:],
        }

    def stage_rollback(self, ctl: Any) -> dict[str, Any]:
        if self.dry_run:
            return {"stage": "auto-rollback", "status": "dry-run"}
        actions = []
        if self._armed_bootsequence or self.mode == "vhdx":
            cmd = "bcdedit /deletevalue {bootmgr} bootsequence"
            try:
                r = ctl.exec(cmd, timeout_ms=30000)
                actions.append({"cmd": cmd, "exit_code": r["exit_code"], "output": r["output"]})
            except Exception as exc:
                actions.append({"cmd": cmd, "error": str(exc)})
        for oem in reversed(self._installed_oem_infs):
            cmd = f'pnputil /delete-driver "{oem}" /uninstall /force'
            try:
                r = ctl.exec(cmd, timeout_ms=60000)
                actions.append({"cmd": cmd, "exit_code": r["exit_code"], "output": r["output"]})
            except Exception as exc:
                actions.append({"cmd": cmd, "error": str(exc)})
        if self.mode == "vhdx":
            try:
                ctl.reboot(force=True, delay_sec=1)
                actions.append({"action": "reboot_to_golden", "ok": True})
            except Exception as exc:
                actions.append({"action": "reboot_to_golden", "ok": False, "error": str(exc)})
        return {"stage": "auto-rollback", "status": "executed", "actions": actions}

    def run(self) -> dict[str, Any]:
        t0 = time.monotonic()
        stages: list[dict[str, Any]] = []
        overall_ok = False
        rolled_back = False

        # Stage 1: Host unit tests
        s1 = self.stage_unit_tests()
        stages.append(s1)
        if s1["status"] == "failed":
            return self._finish(stages, ok=False, rolled_back=False, t0=t0)

        # Stage 2: Incremental single-driver WDK build
        s2 = self.stage_wdk_build()
        stages.append(s2)
        if s2["status"] == "failed":
            return self._finish(stages, ok=False, rolled_back=False, t0=t0)

        # Stages 3-6 require VLink client (unless dry-run)
        tr = None
        ctl = None
        try:
            if not self.dry_run:
                tr, ctl = self._open_client()

            s3 = self.stage_vlink_upload(ctl)
            stages.append(s3)
            if s3["status"] == "failed":
                return self._finish(stages, ok=False, rolled_back=False, t0=t0)

            s4 = self.stage_deploy(ctl)
            stages.append(s4)
            if s4["status"] == "failed":
                if self.auto_rollback and not self.dry_run:
                    stages.append(self.stage_rollback(ctl))
                    rolled_back = True
                return self._finish(stages, ok=False, rolled_back=rolled_back, t0=t0)

            s5 = self.stage_diag(ctl)
            stages.append(s5)
            if s5["status"] == "failed":
                if self.auto_rollback and not self.dry_run:
                    stages.append(self.stage_rollback(ctl))
                    rolled_back = True
                return self._finish(stages, ok=False, rolled_back=rolled_back, t0=t0)

            overall_ok = True
        finally:
            self._close_transport(tr)

        return self._finish(stages, ok=overall_ok, rolled_back=rolled_back, t0=t0)

    def _finish(self, stages: list[dict[str, Any]], *, ok: bool, rolled_back: bool, t0: float) -> dict[str, Any]:
        return {
            "schema": "asiwin.dev_driver_cycle/1",
            "timestamp_utc": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
            "drivers": self.drivers,
            "mode": self.mode,
            "profile": self.profile,
            "dry_run": self.dry_run,
            "ok": ok,
            "rolled_back": rolled_back,
            "elapsed_s": round(time.monotonic() - t0, 2),
            "stages": stages,
        }


def build_parser() -> argparse.ArgumentParser:
    default_vlink_dev = vlink_ctl.discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", DEFAULT_VLINK_DEV)
    default_proxy_dev = vlink_ctl.discover_usbmodem_dev("ASIWIN_M1N1_DEV", "1", DEFAULT_PROXY_DEV)

    ap = argparse.ArgumentParser(
        description="Orchestrate unit-test -> incremental WDK build -> VLink upload -> deploy -> asiwin_diag -> auto-rollback."
    )
    ap.add_argument(
        "--driver",
        action="append",
        required=True,
        help="Driver name(s) (repeatable or comma-separated, e.g. ApplePower or AppleAns,AppleAgx or AsiWinAgent)",
    )
    ap.add_argument(
        "--mode",
        choices=["auto", "hotswap", "vhdx"],
        default="auto",
        help="Deployment mode: 'hotswap' (pnputil), 'vhdx' (1-shot diff VHDX), or 'auto' (vhdx for AppleAns, hotswap otherwise)",
    )
    ap.add_argument(
        "--profile",
        default=None,
        help="Target Mac/SoC profile for crash triage (e.g. mac14_2, mac16_13, t8132, t6041; default: legacy M2 auto)",
    )
    ap.add_argument(
        "--soc",
        default=None,
        help="Optional SoC alias for --profile (e.g. t8112, t8132, t6040, t6041)",
    )
    ap.add_argument("--dev", default=default_vlink_dev, help=f"VLink serial device (default: {default_vlink_dev})")
    ap.add_argument("--proxy-dev", default=default_proxy_dev, help=f"m1n1 proxy device for crash triage (default: {default_proxy_dev})")
    ap.add_argument("--signed-root", default=str(DEFAULT_SIGNED_ROOT))
    ap.add_argument("--stage-dir", default="C:\\AsiWinStage")
    ap.add_argument("--parent-vhdx", default="C:\\AsiWin\\golden.vhdx")
    ap.add_argument("--diff-vhdx", default="C:\\AsiWin\\test_diff.vhdx")
    ap.add_argument("--bcd-guid", default=None)
    ap.add_argument("--diag-exe", default="C:\\AsiWin\\asiwin_diag.exe")
    ap.add_argument("--diag-timeout", type=float, default=90.0)
    ap.add_argument("--boot-timeout", type=float, default=120.0)
    ap.add_argument("--start-vm", action="store_true", help="Allow incremental WDK build to start Parallels VM")
    ap.add_argument("--skip-unit-tests", action="store_true")
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--skip-upload", action="store_true")
    ap.add_argument("--no-rollback", action="store_true", help="Disable automatic rollback on deploy/diag failure")
    ap.add_argument("--dry-run", action="store_true", help="Print planned stages without touching VM or target Mac")
    ap.add_argument("--report-out", default=None, help="Optional path to save JSON cycle report")
    ap.add_argument("--json", action="store_true", help="Emit JSON summary to stdout")
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    orch = DriverCycleOrchestrator(
        drivers=args.driver,
        mode=args.mode,
        vlink_dev=args.dev,
        proxy_dev=args.proxy_dev,
        profile=args.profile,
        soc=args.soc,
        signed_root=Path(args.signed_root),
        stage_dir=args.stage_dir,
        parent_vhdx=args.parent_vhdx,
        diff_vhdx=args.diff_vhdx,
        bcd_guid=args.bcd_guid,
        diag_exe=args.diag_exe,
        diag_timeout=args.diag_timeout,
        boot_timeout=args.boot_timeout,
        start_vm=args.start_vm,
        skip_unit_tests=args.skip_unit_tests,
        skip_build=args.skip_build,
        skip_upload=args.skip_upload,
        auto_rollback=not args.no_rollback,
        dry_run=args.dry_run,
    )
    report = orch.run()
    if args.report_out:
        rp = Path(args.report_out)
        rp.parent.mkdir(parents=True, exist_ok=True)
        rp.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        status = "PASS" if report["ok"] else "FAIL"
        print(
            f"[DEV-CYCLE] {status} | drivers={','.join(report['drivers'])} | "
            f"mode={report['mode']} | rolled_back={report['rolled_back']} | "
            f"elapsed={report['elapsed_s']}s"
        )
        for st in report["stages"]:
            print(f"  - {st['stage']:15s}: {st['status']}")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

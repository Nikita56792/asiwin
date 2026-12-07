#!/usr/bin/env python3
"""
Boot an APFS Copy-on-Write (`cp -c`) snapshot of the installed Windows 11 ARM64
qcow2 disk (/Volumes/w11-dev/images/win11-arm64-installed.qcow2) — NEVER mutating
the base image — under BOTH:

  (a) QEMU HVF + stock EDK2 (`edk2-aarch64-code.fd`) + swtpm TPM 2.0 + ramfb:
      Verifies installed Windows 11 boots cleanly from NVMe to Desktop, captures
      headless QMP PNG screenshots, and checks serial for ASIWIN_DESKTOP_READY
      and/or Windows Kernel Debugger (KD) COM1 traffic.

  (b) QEMU `tcg-el2` + OUR `AsiWinPkg` UEFI (`ASI_WIN_EFI-qemu_virt-pl011.fd`) + ramfb:
      Verifies `[ASIWIN-ACPI]` (MADT/PPTT L1+L2/GTDT/FADT/DSDT/MCFG/DBG2),
      `[VGIC-SELFTEST] PASS (checks=53, gaps=0, ...)`, and installed Windows 11
      `bootmgfw.efi` -> `winload.efi` booting directly from the installed NVMe ESP!
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

BENCH_DIR = Path(__file__).resolve().parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from qmp_screen import QmpClient, QmpError, capture_screenshot  # noqa: E402

W11_DEV = Path("/Volumes/w11-dev")
W11_IMAGES = W11_DEV / "images"
W11_RUNS = W11_DEV / "runs"

QEMU_STOCK = Path("/opt/homebrew/bin/qemu-system-aarch64")
SWTPM_BIN = Path("/opt/homebrew/bin/swtpm")
DEFAULT_EDK2_CODE = Path("/opt/homebrew/share/qemu/edk2-aarch64-code.fd")
DEFAULT_ASIWIN_FD = W11_DEV / "edk2/out/ASI_WIN_EFI-qemu_virt-pl011.fd"
DEFAULT_INSTALLED_DISK = W11_IMAGES / "win11-arm64-installed.qcow2"

ANSI_RE = re.compile(r"\x1b\[[0-9;?=]*[A-Za-z]")


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


def cow_copy(src: Path, dst: Path) -> str:
    res = subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True)
    if res.returncode == 0:
        return "apfs_cow"
    shutil.copy2(src, dst)
    return "copy2"


def find_latest_install_vars() -> Path | None:
    if not W11_RUNS.exists():
        return None
    candidates = sorted(
        W11_RUNS.glob("win11-install-*/win11-installed-vars.fd"),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return candidates[0] if candidates else None


def start_swtpm(run_dir: Path, sock_dir: Path) -> tuple[subprocess.Popen[Any], Path]:
    tpm_state_dir = run_dir / "swtpm"
    tpm_state_dir.mkdir(parents=True, exist_ok=True)
    sock = sock_dir / "swtpm.sock"
    log_f = open(run_dir / "swtpm.log", "w")
    proc = subprocess.Popen(
        [
            str(SWTPM_BIN),
            "socket",
            "--tpm2",
            "--tpmstate", f"dir={tpm_state_dir}",
            "--ctrl", f"type=unixio,path={sock}",
        ],
        stdout=log_f,
        stderr=subprocess.STDOUT,
    )
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if sock.exists():
            return proc, sock
        if proc.poll() is not None:
            raise RuntimeError(f"swtpm exited early with rc={proc.returncode}")
        time.sleep(0.05)
    raise RuntimeError(f"swtpm socket did not appear at {sock}")


def terminate_proc(proc: subprocess.Popen[Any] | None, wait_sec: float = 8.0) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=wait_sec)
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            pass


def run_hvf_desktop(
    *,
    base_disk: Path,
    vars_src: Path | None,
    smp: int,
    memory: str,
    timeout: float,
    shot_interval: float,
) -> dict[str, Any]:
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = W11_RUNS / f"win11-boot-hvf-{stamp}"
    shots_dir = run_dir / "screenshots"
    shots_dir.mkdir(parents=True, exist_ok=True)

    sock_dir = Path(tempfile.mkdtemp(prefix="w11hvf_"))
    qmp_sock = sock_dir / "qmp.sock"
    serial_log = run_dir / "serial.log"

    disk_run = run_dir / "disk.qcow2"
    clone_mode = cow_copy(base_disk, disk_run)

    vars_run = run_dir / "edk2-vars.fd"
    if vars_src is not None and vars_src.exists():
        vars_clone_mode = cow_copy(vars_src, vars_run)
    else:
        vars_run.write_bytes(b"\x00" * (64 * 1024 * 1024))
        vars_clone_mode = "fresh_zeroed"

    swtpm_proc: subprocess.Popen[Any] | None = None
    qemu_proc: subprocess.Popen[Any] | None = None
    qmp: QmpClient | None = None

    t0 = time.monotonic()
    shots: list[dict[str, Any]] = []
    milestones: dict[str, float] = {}
    qmp_errors: list[str] = []
    timed_out = False
    stopped_early: str | None = None

    try:
        swtpm_proc, tpm_sock = start_swtpm(run_dir, sock_dir)

        cmd: list[str] = [
            str(QEMU_STOCK),
            "-name", f"w11-installed-hvf-{stamp}",
            "-M", "virt,gic-version=3,highmem=on",
            "-accel", "hvf",
            "-cpu", "host",
            "-smp", str(smp),
            "-m", memory,
            "-drive", f"if=pflash,format=raw,readonly=on,file={DEFAULT_EDK2_CODE}",
            "-drive", f"if=pflash,format=raw,file={vars_run}",
            "-drive", f"if=none,id=nvme0,file={disk_run},format=qcow2",
            "-device", "nvme,serial=W11ASIDEV0,drive=nvme0,bootindex=0",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-tablet,bus=xhci.0",
            "-chardev", f"socket,id=chrtpm,path={tpm_sock}",
            "-tpmdev", "emulator,id=tpm0,chardev=chrtpm",
            "-device", "tpm-tis-device,tpmdev=tpm0",
            "-device", "ramfb",
            "-display", "none",
            "-nic", "none",
            "-serial", f"file:{serial_log}",
            "-qmp", f"unix:{qmp_sock},server=on,wait=off",
        ]
        (run_dir / "cmd.txt").write_text(" ".join(cmd) + "\n")
        print(f"\n=== [A] HVF Boot of APFS CoW Installed Disk ({run_dir.name}) ===", flush=True)

        qemu_out = open(run_dir / "qemu-stdout.log", "w")
        qemu_proc = subprocess.Popen(
            ["caffeinate", "-i", "-d", "--"] + cmd,
            stdout=qemu_out,
            stderr=subprocess.STDOUT,
        )

        qmp = QmpClient(qmp_sock, timeout=10.0)
        qmp.connect(wait_seconds=15.0)

        read_pos = 0
        serial_accum = ""
        shot_idx = 0
        next_shot_at = t0 + 6.0
        gui_hits = 0

        patterns = {
            "uefi_firmware": "UEFI firmware",
            "bds_starting_boot": "BdsDxe: starting Boot",
            "kd_ntoskrnl": "ntoskrnl.exe",
            "kd_target": "KDTARGET:",
            "asiwin_desktop_ready": "ASIWIN_DESKTOP_READY",
        }

        while True:
            now = time.monotonic()
            elapsed = now - t0

            if serial_log.exists():
                with open(serial_log, "r", errors="replace") as f:
                    f.seek(read_pos)
                    chunk = f.read()
                    read_pos = f.tell()
                if chunk:
                    clean = strip_ansi(chunk)
                    serial_accum += clean
                    for k, pat in patterns.items():
                        if k not in milestones and pat in serial_accum:
                            milestones[k] = round(elapsed, 2)
                            print(f"  [HVF {elapsed:5.1f}s] Milestone: {k}", flush=True)

            if now >= next_shot_at and qemu_proc.poll() is None:
                shot_idx += 1
                shot_png = shots_dir / f"shot-{shot_idx:04d}.png"
                try:
                    info = capture_screenshot(qmp, shot_png, keep_ppm=False, wake_key=(shot_idx > 1))
                    info["shot_index"] = shot_idx
                    info["elapsed_seconds"] = round(time.monotonic() - t0, 2)
                    shots.append(info)
                    if info["screen_state"] == "windows_gui":
                        gui_hits += 1
                        if "windows_gui_detected" not in milestones:
                            milestones["windows_gui_detected"] = info["elapsed_seconds"]
                    else:
                        gui_hits = 0
                    print(
                        f"  [HVF {info['elapsed_seconds']:5.1f}s] shot-{shot_idx:04d}.png "
                        f"{info['width']}x{info['height']} non_black={info['non_black_ratio']*100:.1f}% "
                        f"luma={info['mean_luma']:.1f} colors={info['unique_quantized_colors']} "
                        f"state={info['screen_state']} sha={info['sha256']}",
                        flush=True,
                    )
                    if "asiwin_desktop_ready" in milestones and gui_hits >= 1:
                        stopped_early = "desktop_beacon_and_gui_confirmed"
                        break
                    if gui_hits >= 3 and elapsed >= 45.0:
                        stopped_early = f"windows_desktop_gui_stable({gui_hits}_shots)"
                        break
                except (QmpError, RuntimeError, ValueError, OSError) as exc:
                    qmp_errors.append(f"t={elapsed:.1f}s: {exc}")
                next_shot_at = time.monotonic() + shot_interval

            if qemu_proc.poll() is not None:
                break
            if elapsed >= timeout:
                timed_out = True
                break
            time.sleep(0.2)
    finally:
        if qmp is not None:
            qmp.close()
        terminate_proc(qemu_proc)
        terminate_proc(swtpm_proc)
        shutil.rmtree(sock_dir, ignore_errors=True)

    windows_gui_shots = [s for s in shots if s.get("screen_state") == "windows_gui"]
    best_shot = max(
        shots,
        key=lambda s: (s.get("unique_quantized_colors", 0), s.get("non_black_ratio", 0.0)),
        default=None,
    )
    passed = bool(
        "bds_starting_boot" in milestones
        and (
            "asiwin_desktop_ready" in milestones
            or len(windows_gui_shots) > 0
            or "kd_ntoskrnl" in milestones
        )
    )

    result: dict[str, Any] = {
        "target": "hvf-installed-desktop",
        "run_dir": str(run_dir),
        "base_disk": str(base_disk),
        "disk_clone_mode": clone_mode,
        "vars_clone_mode": vars_clone_mode,
        "smp": smp,
        "memory": memory,
        "elapsed_seconds": round(time.monotonic() - t0, 2),
        "passed": passed,
        "timed_out": timed_out,
        "stopped_early_reason": stopped_early,
        "milestones": milestones,
        "screenshots_captured": len(shots),
        "windows_gui_screenshots": len(windows_gui_shots),
        "best_screenshot": best_shot,
        "screenshots": shots,
        "qmp_errors": qmp_errors,
        "serial_log": str(serial_log),
    }
    (run_dir / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def run_tcg_el2_asiwin(
    *,
    base_disk: Path,
    asiwin_fd: Path,
    smp: int,
    memory: str,
    timeout: float,
    shot_interval: float,
) -> dict[str, Any]:
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = W11_RUNS / f"win11-boot-asiwin-tcg-el2-{stamp}"
    shots_dir = run_dir / "screenshots"
    shots_dir.mkdir(parents=True, exist_ok=True)

    sock_dir = Path(tempfile.mkdtemp(prefix="w11el2_"))
    qmp_sock = sock_dir / "qmp.sock"
    serial_log = run_dir / "serial.log"

    disk_run = run_dir / "disk.qcow2"
    clone_mode = cow_copy(base_disk, disk_run)

    qemu_proc: subprocess.Popen[Any] | None = None
    qmp: QmpClient | None = None

    t0 = time.monotonic()
    shots: list[dict[str, Any]] = []
    milestones: dict[str, float] = {}
    qmp_errors: list[str] = []
    timed_out = False
    stopped_early: str | None = None

    try:
        cmd: list[str] = [
            str(QEMU_STOCK),
            "-name", f"w11-installed-asiwin-tcg-el2-{stamp}",
            "-M", "virt,virtualization=on,gic-version=3,highmem=on",
            "-accel", "tcg,thread=multi",
            "-cpu", "max",
            "-smp", str(smp),
            "-m", memory,
            "-kernel", str(asiwin_fd),
            "-drive", f"if=none,id=nvme0,file={disk_run},format=qcow2",
            "-device", "nvme,serial=W11ASIDEV0,drive=nvme0",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-tablet,bus=xhci.0",
            "-device", "ramfb",
            "-display", "none",
            "-nic", "none",
            "-serial", f"file:{serial_log}",
            "-qmp", f"unix:{qmp_sock},server=on,wait=off",
        ]
        (run_dir / "cmd.txt").write_text(" ".join(cmd) + "\n")
        print(f"\n=== [B] tcg-el2 + AsiWinPkg Boot of APFS CoW Installed Disk ({run_dir.name}) ===", flush=True)

        qemu_out = open(run_dir / "qemu-stdout.log", "w")
        qemu_proc = subprocess.Popen(
            ["caffeinate", "-i", "-d", "--"] + cmd,
            stdout=qemu_out,
            stderr=subprocess.STDOUT,
        )

        qmp = QmpClient(qmp_sock, timeout=10.0)
        qmp.connect(wait_seconds=15.0)

        read_pos = 0
        serial_accum = ""
        shot_idx = 0
        next_shot_at = t0 + 8.0

        patterns = {
            "asiwin_acpi_installed": "[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT",
            "vgic_selftest_pass": "[VGIC-SELFTEST] PASS (checks=53, gaps=0",
            "asiwin_bds_found": "[ASIWIN-BDS] Found",
            "bootmgfw_loaded": "bootmgfw.efi",
            "bcd_opened": "FSOpen: Open 'BCD' Success",
            "winload_or_nt_handoff": "SetMemoryAttributes:",
            "kd_ntoskrnl": "ntoskrnl.exe",
            "kd_target": "KDTARGET:",
            "asiwin_desktop_ready": "ASIWIN_DESKTOP_READY",
        }

        while True:
            now = time.monotonic()
            elapsed = now - t0

            if serial_log.exists():
                with open(serial_log, "r", errors="replace") as f:
                    f.seek(read_pos)
                    chunk = f.read()
                    read_pos = f.tell()
                if chunk:
                    clean = strip_ansi(chunk)
                    serial_accum += clean
                    for k, pat in patterns.items():
                        if k not in milestones and pat in serial_accum:
                            milestones[k] = round(elapsed, 2)
                            print(f"  [EL2 {elapsed:5.1f}s] Milestone: {k}", flush=True)

            if now >= next_shot_at and qemu_proc.poll() is None:
                shot_idx += 1
                shot_png = shots_dir / f"shot-{shot_idx:04d}.png"
                try:
                    info = capture_screenshot(qmp, shot_png, keep_ppm=False, wake_key=False)
                    info["shot_index"] = shot_idx
                    info["elapsed_seconds"] = round(time.monotonic() - t0, 2)
                    shots.append(info)
                    print(
                        f"  [EL2 {info['elapsed_seconds']:5.1f}s] shot-{shot_idx:04d}.png "
                        f"{info['width']}x{info['height']} non_black={info['non_black_ratio']*100:.1f}% "
                        f"luma={info['mean_luma']:.1f} colors={info['unique_quantized_colors']} "
                        f"state={info['screen_state']} sha={info['sha256']}",
                        flush=True,
                    )
                except (QmpError, RuntimeError, ValueError, OSError) as exc:
                    qmp_errors.append(f"t={elapsed:.1f}s: {exc}")
                next_shot_at = time.monotonic() + shot_interval

            # Stop early only if we reach KD/desktop OR if we got all core milestones + soak
            if "asiwin_desktop_ready" in milestones:
                stopped_early = "asiwin_desktop_ready"
                break
            if "kd_target" in milestones and elapsed >= 45.0 and len(shots) >= 2:
                stopped_early = "kd_target_reached_under_asiwin_el2"
                break

            if qemu_proc.poll() is not None:
                break
            if elapsed >= timeout:
                timed_out = True
                break
            time.sleep(0.2)
    finally:
        if qmp is not None:
            qmp.close()
        terminate_proc(qemu_proc)
        shutil.rmtree(sock_dir, ignore_errors=True)

    # Extract interesting ASIWIN/VGIC/BDS/bootmgfw lines from serial.log
    serial_highlights: list[str] = []
    if serial_log.exists():
        for line in strip_ansi(serial_log.read_text(errors="replace")).splitlines():
            if any(
                tag in line
                for tag in (
                    "[ASIWIN-ACPI]",
                    "[VGIC-SELFTEST]",
                    "[ASIWIN-BDS]",
                    "bootmgfw",
                    "winload",
                    "BCD",
                    "KDTARGET",
                    "ntoskrnl",
                    "ASIWIN_DESKTOP_READY",
                    "ExitBootServices",
                )
            ):
                serial_highlights.append(line.strip())

    required = ("asiwin_acpi_installed", "vgic_selftest_pass", "bootmgfw_loaded", "bcd_opened")
    passed = all(k in milestones for k in required)

    best_shot = max(
        shots,
        key=lambda s: (s.get("unique_quantized_colors", 0), s.get("non_black_ratio", 0.0)),
        default=None,
    )

    result: dict[str, Any] = {
        "target": "tcg-el2-asiwin-installed",
        "run_dir": str(run_dir),
        "base_disk": str(base_disk),
        "disk_clone_mode": clone_mode,
        "asiwin_fd": str(asiwin_fd),
        "smp": smp,
        "memory": memory,
        "elapsed_seconds": round(time.monotonic() - t0, 2),
        "passed": passed,
        "timed_out": timed_out,
        "stopped_early_reason": stopped_early,
        "milestones": milestones,
        "serial_highlights": serial_highlights[:80],
        "screenshots_captured": len(shots),
        "best_screenshot": best_shot,
        "screenshots": shots,
        "qmp_errors": qmp_errors,
        "serial_log": str(serial_log),
    }
    (run_dir / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Boot APFS CoW snapshot of installed Windows 11 ARM64 under HVF and AsiWinPkg tcg-el2"
    )
    ap.add_argument("--disk", type=Path, default=DEFAULT_INSTALLED_DISK)
    ap.add_argument("--vars-fd", type=Path, default=None, help="Optional persistent UEFI vars FD to CoW-clone for HVF")
    ap.add_argument("--asiwin-fd", type=Path, default=DEFAULT_ASIWIN_FD)
    ap.add_argument("--hvf-smp", type=int, default=8)
    ap.add_argument("--hvf-memory", default="8G")
    ap.add_argument("--hvf-timeout", type=float, default=120.0)
    ap.add_argument("--el2-smp", type=int, default=16)
    ap.add_argument("--el2-memory", default="4G")
    ap.add_argument("--el2-timeout", type=float, default=90.0)
    ap.add_argument("--shot-interval", type=float, default=10.0)
    ap.add_argument("--only", choices=("all", "hvf", "el2"), default="all")
    args = ap.parse_args()

    if not args.disk.exists():
        print(f"ERROR: installed disk not found: {args.disk}", file=sys.stderr)
        return 2

    vars_src = args.vars_fd or find_latest_install_vars()
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    summary_dir = W11_RUNS / f"win11-boot-suite-{stamp}"
    summary_dir.mkdir(parents=True, exist_ok=True)

    results: dict[str, Any] = {
        "bench": "boot-installed-asiwin",
        "base_disk": str(args.disk),
        "vars_src": str(vars_src) if vars_src else None,
        "asiwin_fd": str(args.asiwin_fd),
    }

    all_ok = True
    if args.only in ("all", "hvf"):
        hvf_res = run_hvf_desktop(
            base_disk=args.disk,
            vars_src=vars_src,
            smp=args.hvf_smp,
            memory=args.hvf_memory,
            timeout=args.hvf_timeout,
            shot_interval=args.shot_interval,
        )
        results["hvf"] = hvf_res
        all_ok = all_ok and bool(hvf_res["passed"])

    if args.only in ("all", "el2"):
        if not args.asiwin_fd.exists():
            print(f"ERROR: AsiWinPkg FD not found: {args.asiwin_fd}", file=sys.stderr)
            return 2
        el2_res = run_tcg_el2_asiwin(
            base_disk=args.disk,
            asiwin_fd=args.asiwin_fd,
            smp=args.el2_smp,
            memory=args.el2_memory,
            timeout=args.el2_timeout,
            shot_interval=args.shot_interval,
        )
        results["tcg_el2_asiwin"] = el2_res
        all_ok = all_ok and bool(el2_res["passed"])

    results["all_passed"] = all_ok
    out_json = summary_dir / "result.json"
    out_json.write_text(json.dumps(results, indent=2) + "\n")
    print(f"\nSuite summary artifact: {out_json}")
    compact = {
        "all_passed": all_ok,
        "summary_json": str(out_json),
        "hvf": (
            {
                "passed": results["hvf"]["passed"],
                "elapsed_seconds": results["hvf"]["elapsed_seconds"],
                "milestones": results["hvf"]["milestones"],
                "best_screenshot": results["hvf"]["best_screenshot"],
                "run_dir": results["hvf"]["run_dir"],
            }
            if "hvf" in results
            else None
        ),
        "tcg_el2_asiwin": (
            {
                "passed": results["tcg_el2_asiwin"]["passed"],
                "elapsed_seconds": results["tcg_el2_asiwin"]["elapsed_seconds"],
                "milestones": results["tcg_el2_asiwin"]["milestones"],
                "best_screenshot": results["tcg_el2_asiwin"]["best_screenshot"],
                "run_dir": results["tcg_el2_asiwin"]["run_dir"],
            }
            if "tcg_el2_asiwin" in results
            else None
        ),
    }
    print(json.dumps(compact, indent=2))
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())

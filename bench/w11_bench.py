#!/usr/bin/env python3
"""
End-to-End Windows 11 ARM64 EL2 & HVF QEMU Boot + Headless Screenshot Bench.

Modeled after the isolated screenshot/telemetry harness discipline:
  - Per-run APFS Copy-on-Write (`cp -c`) disk & NVRAM isolation in /Volumes/w11-dev/runs/<run-id>/
  - Headless `-device ramfb -display none` + QMP `screendump` PPM -> PNG (via macOS sips)
    with pure-Python pixel telemetry (works without stealing focus or Cocoa permissions)
  - Isolated per-run `swtpm` TPM 2.0 daemon (auto-cleaned on exit)
  - Strict PID-only cleanup (never touches unrelated QEMU/UTM/Parallels processes)
  - `caffeinate -i -d` to prevent macOS App Nap throttling
  - Structured `result.json`, `serial.log`, `cmd.txt`, and PNG screenshots per run

Subcommands:
  hvf-winram  Boot live Windows 11 ARM64 (`winram.img`) on Apple HVF with ramfb + swtpm + screendump
  el2-chain   Chain-boot Watari EL2 (`wel2.bin`) + EDK2 (`ASI_WIN_EFI.fd`) in `tcg-el2` or `watari-aic` (`ram-base=0x800000000`)
  readiness   Read-only host WDK/Parallels/LLVM Windows ARM64 cross-compile readiness inspection
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

# Ensure sibling imports work regardless of CWD
BENCH_DIR = Path(__file__).resolve().parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from qmp_screen import QmpClient, QmpError, capture_screenshot  # noqa: E402

W11_ROOT = Path("/Users/nikitasyzdykov/Desktop/w11")
W11_DEV = Path("/Volumes/w11-dev")
W11_RUNS = W11_DEV / "runs"

QEMU_STOCK = Path("/opt/homebrew/bin/qemu-system-aarch64")
QEMU_WATARI = W11_DEV / "qemu/watari-build/qemu-system-aarch64"
SWTPM_BIN = Path("/opt/homebrew/bin/swtpm")

DEFAULT_EDK2_CODE = Path("/opt/homebrew/share/qemu/edk2-aarch64-code.fd")
DEFAULT_WINRAM_IMG = W11_DEV / "images/winram.img"
DEFAULT_WEL2_CHAIN = W11_ROOT / "source/WatariBoot-main/el2/boot/build-chain/wel2.bin"
DEFAULT_ASIWIN_PL011_FD = W11_DEV / "edk2/out/ASI_WIN_EFI-qemu_virt-pl011.fd"
DEFAULT_ASIWIN_T6041_FD = W11_DEV / "edk2/out/ASI_WIN_EFI-t6041-hvc.fd"
DEFAULT_ASIWIN_LOCAL_FD = W11_ROOT / "firmware/build/ASI_WIN_EFI.fd"

ANSI_RE = re.compile(r"\x1b\[[0-9;?=]*[A-Za-z]")

CRASH_SIGNATURES = (
    "*** STOP:",
    "BUGCHECK",
    "HAL_INITIALIZATION_FAILED",
    "CRITICAL_PROCESS_DIED",
    "PANIC:",
    "ASSERT [",
    "Synchronous Exception at",
    "UNEXPECTED EXCEPTION",
    "Watari EL2: halted",
    "Fatal error",
)


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


def cow_copy(src: Path, dst: Path) -> str:
    """APFS Copy-on-Write clone when possible; fallback to shutil.copy2."""
    res = subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True)
    if res.returncode == 0:
        return "apfs_cow"
    shutil.copy2(src, dst)
    return "copy2"


def make_run_dir(prefix: str) -> Path:
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    base = W11_RUNS if W11_DEV.exists() else Path(tempfile.gettempdir()) / "w11-runs"
    run_dir = base / f"{prefix}-{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)
    return run_dir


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


def terminate_proc(proc: subprocess.Popen[Any] | None, wait_sec: float = 5.0) -> None:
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


def run_hvf_winram(args: argparse.Namespace) -> int:
    winram = Path(args.image)
    if not winram.exists():
        print(f"ERROR: winram image not found: {winram}", file=sys.stderr)
        return 2
    if not QEMU_STOCK.exists():
        print(f"ERROR: stock QEMU not found: {QEMU_STOCK}", file=sys.stderr)
        return 2
    if not DEFAULT_EDK2_CODE.exists():
        print(f"ERROR: EDK2 code FD not found: {DEFAULT_EDK2_CODE}", file=sys.stderr)
        return 2

    run_dir = make_run_dir(args.label or "bench-hvf-winram")
    shots_dir = run_dir / "screenshots"
    if args.screendump:
        shots_dir.mkdir(parents=True, exist_ok=True)

    # Use short socket path under /tmp to stay well below macOS AF_UNIX 104-byte limit
    sock_dir = Path(tempfile.mkdtemp(prefix="w11b_"))
    qmp_sock = sock_dir / "qmp.sock"

    swtpm_proc: subprocess.Popen[Any] | None = None
    qemu_proc: subprocess.Popen[Any] | None = None
    qmp: QmpClient | None = None

    t0 = time.monotonic()
    shots: list[dict[str, Any]] = []
    milestones: dict[str, float] = {}
    crash_line: str | None = None
    timed_out = False
    stopped_early_reason: str | None = None
    qmp_errors: list[str] = []

    try:
        disk_run = run_dir / f"disk{winram.suffix}"
        clone_mode = cow_copy(winram, disk_run)

        vars_dst = run_dir / "edk2-vars.fd"
        vars_dst.write_bytes(b"\x00" * (64 * 1024 * 1024))

        tpm_sock: Path | None = None
        if args.tpm:
            swtpm_proc, tpm_sock = start_swtpm(run_dir, sock_dir)

        serial_log = run_dir / "serial.log"
        cmd: list[str] = [
            str(QEMU_STOCK),
            "-name", f"w11-bench-hvf-{run_dir.name}",
            "-M", "virt,gic-version=3,highmem=on",
            "-accel", "hvf",
            "-cpu", "host",
            "-smp", str(args.smp),
            "-m", args.memory,
            "-drive", f"if=pflash,format=raw,readonly=on,file={DEFAULT_EDK2_CODE}",
            "-drive", f"if=pflash,format=raw,file={vars_dst}",
            "-drive", f"if=none,id=nvme0,file={disk_run},format=raw",
            "-device", "nvme,serial=W11ASIDEV0,drive=nvme0",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-tablet,bus=xhci.0",
            "-device", "ramfb",
            "-display", "cocoa" if args.cocoa else "none",
            "-nic", "none",
            "-serial", f"file:{serial_log}",
            "-qmp", f"unix:{qmp_sock},server=on,wait=off",
        ]
        if tpm_sock is not None:
            cmd += [
                "-chardev", f"socket,id=chrtpm,path={tpm_sock}",
                "-tpmdev", "emulator,id=tpm0,chardev=chrtpm",
                "-device", "tpm-tis-device,tpmdev=tpm0",
            ]

        (run_dir / "cmd.txt").write_text(" ".join(cmd) + "\n")

        qemu_out = open(run_dir / "qemu-stdout.log", "w")
        qemu_proc = subprocess.Popen(
            ["caffeinate", "-i", "-d", "--"] + cmd,
            stdout=qemu_out,
            stderr=subprocess.STDOUT,
        )

        if args.screendump:
            qmp = QmpClient(qmp_sock, timeout=10.0)
            qmp.connect(wait_seconds=15.0)

        read_pos = 0
        serial_accum = ""
        next_shot_at = t0 + max(1.0, float(args.first_shot_delay))
        shot_idx = 0
        gui_hits = 0

        milestone_patterns = {
            "uefi_firmware": "UEFI firmware",
            "tpm2_pcr_ready": "Tpm2GetCapabilityPcrs",
            "bds_starting_nvme": "BdsDxe: starting Boot",
            "winpe_loading_files": "Loading files...",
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
                    for key, pat in milestone_patterns.items():
                        if key not in milestones and pat in serial_accum:
                            milestones[key] = round(elapsed, 2)
                    for line in clean.splitlines():
                        for sig in CRASH_SIGNATURES:
                            if sig in line and crash_line is None:
                                crash_line = line.strip()
                                break
                    if crash_line is not None:
                        break

            if args.screendump and qmp is not None and now >= next_shot_at:
                shot_idx += 1
                shot_png = shots_dir / f"shot-{shot_idx:04d}.png"
                try:
                    info = capture_screenshot(
                        qmp,
                        shot_png,
                        keep_ppm=args.keep_ppm,
                        wake_key=(shot_idx > 1),
                    )
                    info["shot_index"] = shot_idx
                    info["elapsed_seconds"] = round(time.monotonic() - t0, 2)
                    shots.append(info)
                    if info["screen_state"] == "windows_gui" and "bds_starting_nvme" in milestones:
                        if "windows_gui_detected" not in milestones:
                            milestones["windows_gui_detected"] = info["elapsed_seconds"]
                        gui_hits += 1
                    elif info["screen_state"] == "graphical_active":
                        gui_hits = 0
                    else:
                        gui_hits = 0
                    print(
                        f"[{info['elapsed_seconds']:6.2f}s] shot-{shot_idx:04d}.png "
                        f"{info['width']}x{info['height']} non_black={info['non_black_ratio']*100:.2f}% "
                        f"luma={info['mean_luma']:.1f} colors={info['unique_quantized_colors']} "
                        f"state={info['screen_state']} sha={info['sha256']}",
                        flush=True,
                    )
                    if (
                        args.stop_on_gui
                        and "windows_gui_detected" in milestones
                        and gui_hits >= args.gui_stable_shots
                        and elapsed >= args.min_runtime
                    ):
                        stopped_early_reason = f"windows_gui_confirmed({gui_hits}_shots)"
                        break
                except (QmpError, RuntimeError, ValueError, OSError) as exc:
                    qmp_errors.append(f"t={elapsed:.1f}s: {exc}")
                next_shot_at = time.monotonic() + float(args.shot_interval)

            if qemu_proc.poll() is not None:
                break
            if elapsed >= float(args.timeout):
                timed_out = True
                break
            time.sleep(0.15)
    finally:
        if qmp is not None:
            qmp.close()
        terminate_proc(qemu_proc)
        terminate_proc(swtpm_proc)
        shutil.rmtree(sock_dir, ignore_errors=True)

    elapsed_total = round(time.monotonic() - t0, 2)
    non_black_shots = [s for s in shots if s.get("is_non_black")]
    graphical_shots = [s for s in shots if s.get("screen_state") in ("graphical_active", "windows_gui")]
    windows_gui_shots = [s for s in shots if s.get("screen_state") == "windows_gui"]
    best_shot = max(
        shots,
        key=lambda s: (s.get("unique_quantized_colors", 0), s.get("non_black_ratio", 0.0)),
        default=None,
    )

    if args.screendump:
        # With ramfb GOP present, Windows Boot Manager renders graphically rather than ANSI serial.
        win_reached = (
            len(windows_gui_shots) > 0
            or "winpe_loading_files" in milestones
            or (len(non_black_shots) > 0 and len({s["sha256"] for s in non_black_shots}) >= 2)
        )
    else:
        win_reached = "winpe_loading_files" in milestones

    passed = (
        crash_line is None
        and "bds_starting_nvme" in milestones
        and win_reached
        and (not args.screendump or len(non_black_shots) > 0)
    )

    result: dict[str, Any] = {
        "bench": "hvf-winram",
        "mode": "hvf",
        "run_dir": str(run_dir),
        "image": str(winram),
        "disk_clone_mode": clone_mode,
        "tpm_enabled": bool(args.tpm),
        "ramfb_headless": not args.cocoa,
        "smp": args.smp,
        "memory": args.memory,
        "elapsed_seconds": elapsed_total,
        "passed": passed,
        "timed_out": timed_out,
        "stopped_early_reason": stopped_early_reason,
        "crash_line": crash_line,
        "milestones": milestones,
        "screendump_enabled": bool(args.screendump),
        "screenshots_captured": len(shots),
        "non_black_screenshots": len(non_black_shots),
        "graphical_active_screenshots": len(graphical_shots),
        "windows_gui_screenshots": len(windows_gui_shots),
        "best_screenshot": best_shot,
        "screenshots": shots,
        "qmp_errors": qmp_errors,
        "serial_log": str(run_dir / "serial.log"),
        "returncode": qemu_proc.returncode if qemu_proc else None,
    }
    res_path = run_dir / "result.json"
    res_path.write_text(json.dumps(result, indent=2) + "\n")
    print(f"\nResult artifact: {res_path}")
    print(json.dumps({k: v for k, v in result.items() if k != "screenshots"}, indent=2))
    return 0 if passed else 1


def run_el2_chain(args: argparse.Namespace) -> int:
    wel2_bin = Path(args.wel2_bin)
    if not wel2_bin.exists():
        print(f"ERROR: wel2 chain binary not found: {wel2_bin}", file=sys.stderr)
        return 2

    if args.el2_mode == "watari-aic":
        qemu_bin = QEMU_WATARI
        ram_base = int(args.ram_base or "0x800000000", 0)
        machine = f"virt,virtualization=on,gic-version=3,aic=on,ram-base={hex(ram_base)},highmem=on"
    else:
        qemu_bin = QEMU_STOCK
        ram_base = int(args.ram_base or "0x40000000", 0)
        machine = "virt,virtualization=on,gic-version=3,highmem=on"

    abi = args.abi or ("fdt" if (args.el2_mode == "watari-aic" or ram_base >= 0x100000000) else "qemu")

    if args.edk2_fd:
        edk2_fd = Path(args.edk2_fd)
    elif abi == "fdt" and DEFAULT_ASIWIN_T6041_FD.exists():
        edk2_fd = DEFAULT_ASIWIN_T6041_FD
    elif DEFAULT_ASIWIN_PL011_FD.exists():
        edk2_fd = DEFAULT_ASIWIN_PL011_FD
    else:
        edk2_fd = DEFAULT_ASIWIN_LOCAL_FD

    if not edk2_fd.exists():
        print(f"ERROR: EDK2 FD not found: {edk2_fd}", file=sys.stderr)
        return 2

    if not qemu_bin.exists():
        print(f"ERROR: QEMU binary for {args.el2_mode} not found: {qemu_bin}", file=sys.stderr)
        return 2

    guest_addr = int(args.guest_addr, 0) if args.guest_addr else (ram_base + 0x280000)

    append_parts: list[str] = []
    if abi == "fdt":
        append_parts += [
            f"wel2.guest={hex(guest_addr)}",
            "wel2.abi=fdt",
            "wel2.gfdt=build",
        ]
    if args.cpuif in ("trap", "trap-notc"):
        append_parts.append(f"wel2.cpuif={args.cpuif}")
    if args.wel2_args:
        append_parts.append(args.wel2_args)
    append_str = " ".join(append_parts).strip()

    run_dir = make_run_dir(args.label or f"bench-el2-{args.el2_mode}")
    shots_dir = run_dir / "screenshots"
    if args.screendump:
        shots_dir.mkdir(parents=True, exist_ok=True)
    sock_dir = Path(tempfile.mkdtemp(prefix="w11e_"))
    qmp_sock = sock_dir / "qmp.sock"

    serial_log = run_dir / "serial.log"
    cmd: list[str] = [
        str(qemu_bin),
        "-name", f"w11-bench-{args.el2_mode}",
        "-M", machine,
        "-accel", "tcg,thread=multi",
        "-cpu", "max",
        "-smp", str(args.smp),
        "-m", args.memory,
        "-nic", "none",
        "-no-reboot",
        "-kernel", str(wel2_bin),
        "-device", f"loader,file={edk2_fd},addr={hex(guest_addr)},force-raw=on",
        "-serial", f"file:{serial_log}",
        "-qmp", f"unix:{qmp_sock},server=on,wait=off",
    ]
    if append_str:
        cmd += ["-append", append_str]

    if args.screendump:
        cmd += ["-device", "ramfb", "-display", "none"]
    else:
        cmd += ["-display", "none"]

    if args.disk:
        src_disk = Path(args.disk)
        disk_run = run_dir / f"disk{src_disk.suffix}"
        cow_copy(src_disk, disk_run)
        cmd += [
            "-drive", f"if=none,id=nvme0,file={disk_run},format=raw",
            "-device", "nvme,serial=W11ASIDEV0,drive=nvme0",
        ]

    (run_dir / "cmd.txt").write_text(" ".join(cmd) + "\n")

    required_markers: list[str] = list(args.marker) if args.marker else [
        "Watari EL2: hello from EL2",
        "Watari EL2: stage-2 on",
        "Watari EL2: checkpoint 8 ENTER_GUEST",
        "UEFI firmware",
    ]
    if args.el2_mode == "watari-aic" and not args.marker:
        required_markers.append("Watari EL2: AIC at")
        if ram_base >= 0x100000000:
            required_markers.append(f"RAM from the FDT /memory node, base 0x{ram_base:016x}")

    qemu_proc: subprocess.Popen[Any] | None = None
    qmp: QmpClient | None = None
    t0 = time.monotonic()
    hit_markers: dict[str, float] = {}
    shots: list[dict[str, Any]] = []
    crash_line: str | None = None
    timed_out = False
    qmp_errors: list[str] = []

    try:
        qemu_out = open(run_dir / "qemu-stdout.log", "w")
        qemu_proc = subprocess.Popen(
            ["caffeinate", "-i", "-d", "--"] + cmd,
            stdout=qemu_out,
            stderr=subprocess.STDOUT,
        )
        if args.screendump:
            qmp = QmpClient(qmp_sock, timeout=10.0)
            qmp.connect(wait_seconds=15.0)

        read_pos = 0
        serial_accum = ""
        next_shot_at = t0 + max(2.0, float(args.shot_interval))
        shot_idx = 0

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
                    for m in required_markers:
                        if m not in hit_markers and m in serial_accum:
                            hit_markers[m] = round(elapsed, 2)
                    for line in clean.splitlines():
                        for sig in CRASH_SIGNATURES:
                            if sig in line and crash_line is None:
                                crash_line = line.strip()
                                break
                    if crash_line is not None:
                        break

            if args.screendump and qmp is not None and now >= next_shot_at:
                shot_idx += 1
                shot_png = shots_dir / f"shot-{shot_idx:04d}.png"
                try:
                    info = capture_screenshot(qmp, shot_png)
                    info["shot_index"] = shot_idx
                    info["elapsed_seconds"] = round(time.monotonic() - t0, 2)
                    shots.append(info)
                except (QmpError, RuntimeError, ValueError, OSError) as exc:
                    qmp_errors.append(f"t={elapsed:.1f}s: {exc}")
                next_shot_at = time.monotonic() + float(args.shot_interval)

            if len(hit_markers) == len(required_markers) and not args.run_full_timeout:
                # Give 1.5s extra to capture trailing DXE / vGIC lines
                if args.screendump and qmp is not None and not shots:
                    shot_idx += 1
                    try:
                        info = capture_screenshot(qmp, shots_dir / f"shot-{shot_idx:04d}.png")
                        info["shot_index"] = shot_idx
                        info["elapsed_seconds"] = round(time.monotonic() - t0, 2)
                        shots.append(info)
                    except (QmpError, RuntimeError, ValueError, OSError) as exc:
                        qmp_errors.append(f"final: {exc}")
                time.sleep(1.5)
                break

            if qemu_proc.poll() is not None:
                break
            if elapsed >= float(args.timeout):
                timed_out = True
                break
            time.sleep(0.15)
    finally:
        if qmp is not None:
            qmp.close()
        terminate_proc(qemu_proc)
        shutil.rmtree(sock_dir, ignore_errors=True)

    # Final marker pass on full serial.log
    if serial_log.exists():
        full_clean = strip_ansi(serial_log.read_text(errors="replace"))
        for m in required_markers:
            if m not in hit_markers and m in full_clean:
                hit_markers[m] = round(time.monotonic() - t0, 2)

    missing_markers = [m for m in required_markers if m not in hit_markers]
    vgic_selftest_pass = "[VGIC-SELFTEST] PASS" in (
        strip_ansi(serial_log.read_text(errors="replace")) if serial_log.exists() else ""
    )
    passed = (crash_line is None) and (not missing_markers)

    result = {
        "bench": "el2-chain",
        "el2_mode": args.el2_mode,
        "abi": abi,
        "cpuif": args.cpuif,
        "ram_base": hex(ram_base),
        "guest_addr": hex(guest_addr),
        "wel2_bin": str(wel2_bin),
        "edk2_fd": str(edk2_fd),
        "run_dir": str(run_dir),
        "smp": args.smp,
        "memory": args.memory,
        "elapsed_seconds": round(time.monotonic() - t0, 2),
        "passed": passed,
        "timed_out": timed_out,
        "crash_line": crash_line,
        "hit_markers": hit_markers,
        "missing_markers": missing_markers,
        "vgic_selftest_pass": vgic_selftest_pass,
        "screenshots": shots,
        "qmp_errors": qmp_errors,
        "serial_log": str(serial_log),
        "returncode": qemu_proc.returncode if qemu_proc else None,
    }
    res_path = run_dir / "result.json"
    res_path.write_text(json.dumps(result, indent=2) + "\n")
    print(f"Result artifact: {res_path}")
    print(json.dumps(result, indent=2))
    return 0 if passed else 1


def run_readiness(args: argparse.Namespace) -> int:
    """Read-only inspection of Parallels CLI, VMs, and macOS Tier 1 Windows ARM64 cross-compile tools."""
    run_dir = make_run_dir("bench-readiness")

    # 1. Parallels Desktop CLI (STRICTLY READ-ONLY: --version and list -a only)
    prlctl_bin = shutil.which("prlctl")
    parallels_info: dict[str, Any] = {
        "prlctl_path": prlctl_bin,
        "installed": prlctl_bin is not None,
        "version": None,
        "vms": [],
    }
    if prlctl_bin:
        ver = subprocess.run([prlctl_bin, "--version"], capture_output=True, text=True, timeout=10)
        parallels_info["version"] = ver.stdout.strip() or ver.stderr.strip()
        lst = subprocess.run([prlctl_bin, "list", "-a"], capture_output=True, text=True, timeout=10)
        parallels_info["list_raw"] = lst.stdout.strip()
        for line in lst.stdout.splitlines()[1:]:
            parts = line.split(None, 3)
            if len(parts) >= 4:
                parallels_info["vms"].append(
                    {"uuid": parts[0], "status": parts[1], "ip": parts[2], "name": parts[3].strip()}
                )

    # 2. Tier 1 macOS PE/COFF ARM64 cross-compilation toolchain
    env_path = f"/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/opt/homebrew/sbin:{os.environ.get('PATH', '')}"
    tool_names = [
        "clang", "clang-cl", "lld-link", "llvm-readobj", "llvm-objdump",
        "llvm-rc", "llvm-dlltool", "osslsigncode", "xwin",
    ]
    tools_info: dict[str, Any] = {}
    for name in tool_names:
        found = shutil.which(name, path=env_path)
        ver_str = None
        if found and name in ("clang", "lld-link"):
            p = subprocess.run([found, "--version"], capture_output=True, text=True, timeout=10)
            ver_str = p.stdout.splitlines()[0].strip() if p.stdout else None
        tools_info[name] = {"path": found, "version": ver_str}

    # 3. Optional WDK probe execution
    wdk_probe_result: dict[str, Any] | None = None
    if args.run_wdk_probe:
        probe_dir = BENCH_DIR / "wdk_probe"
        env = os.environ.copy()
        env["PATH"] = env_path
        build_proc = subprocess.run(
            ["make", "clean", "all"],
            cwd=str(probe_dir),
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        verify_json = None
        sys_path = probe_dir / "build/wdk_probe.sys"
        if build_proc.returncode == 0 and sys_path.exists():
            ver_proc = subprocess.run(
                [sys.executable, str(probe_dir / "verify_pe_arm64.py"), str(sys_path), "--json"],
                env=env,
                capture_output=True,
                text=True,
                timeout=30,
            )
            if ver_proc.returncode == 0:
                verify_json = json.loads(ver_proc.stdout)
            wdk_probe_result = {
                "build_ok": True,
                "verify_ok": ver_proc.returncode == 0,
                "sys_path": str(sys_path),
                "pe_verification": verify_json,
                "stderr": ver_proc.stderr.strip(),
            }
        else:
            wdk_probe_result = {
                "build_ok": False,
                "verify_ok": False,
                "stdout": build_proc.stdout,
                "stderr": build_proc.stderr,
            }

    report = {
        "bench": "readiness",
        "run_dir": str(run_dir),
        "parallels": parallels_info,
        "tier1_pe_toolchain": tools_info,
        "wdk_probe": wdk_probe_result,
        "tier1_ready": bool(tools_info["clang"]["path"] and tools_info["lld-link"]["path"]),
        "tier2_parallels_vm_present": len(parallels_info["vms"]) > 0,
    }
    res_path = run_dir / "result.json"
    res_path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"Result artifact: {res_path}")
    print(json.dumps(report, indent=2))
    ok = report["tier1_ready"] and (wdk_probe_result is None or wdk_probe_result.get("verify_ok", False))
    return 0 if ok else 1


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Windows 11 ARM64 EL2 & HVF QEMU Boot + Screenshot Bench"
    )
    sub = ap.add_subparsers(dest="command", required=True)

    # hvf-winram
    p_hvf = sub.add_parser("hvf-winram", help="Boot live winram.img on Apple HVF with ramfb + swtpm + QMP screendump")
    p_hvf.add_argument("--image", default=str(DEFAULT_WINRAM_IMG), help="Path to winram.img")
    p_hvf.add_argument("--smp", type=int, default=4)
    p_hvf.add_argument("--memory", default="4G")
    p_hvf.add_argument("--tpm", action="store_true", default=True, help="Attach isolated swtpm TPM 2.0 (default on)")
    p_hvf.add_argument("--no-tpm", dest="tpm", action="store_false", help="Disable swtpm TPM 2.0")
    p_hvf.add_argument("--screendump", action="store_true", help="Enable periodic headless QMP screendump -> PNG")
    p_hvf.add_argument("--shot-interval", type=float, default=5.0, help="Seconds between QMP screenshots")
    p_hvf.add_argument("--first-shot-delay", type=float, default=4.0, help="Seconds before first screenshot")
    p_hvf.add_argument("--stop-on-gui", action="store_true", help="Stop early once graphical_active stabilizes after WinPE load")
    p_hvf.add_argument("--gui-stable-shots", type=int, default=2, help="Consecutive graphical_active shots before --stop-on-gui")
    p_hvf.add_argument("--min-runtime", type=float, default=25.0, help="Minimum runtime seconds before --stop-on-gui can trigger")
    p_hvf.add_argument("--keep-ppm", action="store_true", help="Keep raw .ppm alongside .png")
    p_hvf.add_argument("--cocoa", action="store_true", help="Show Cocoa window instead of headless -display none")
    p_hvf.add_argument("--timeout", type=float, default=65.0)
    p_hvf.add_argument("--label", default="bench-hvf-winram")

    # el2-chain
    p_el2 = sub.add_parser("el2-chain", help="Chain-boot Watari EL2 (wel2.bin) + EDK2 (ASI_WIN_EFI.fd)")
    p_el2.add_argument("--el2-mode", choices=("tcg-el2", "watari-aic"), default="watari-aic")
    p_el2.add_argument("--wel2-bin", default=str(DEFAULT_WEL2_CHAIN), help="Path to Watari EL2 chain binary")
    p_el2.add_argument("--edk2-fd", help="Path to EDK2 FD (defaults to ASI_WIN_EFI-qemu_virt-pl011.fd or t6041-hvc.fd)")
    p_el2.add_argument("--abi", choices=("qemu", "fdt"), default=None, help="EL2->EDK2 hand-off ABI (auto: fdt for watari-aic/highmem, qemu for tcg-el2)")
    p_el2.add_argument("--cpuif", choices=("hw", "trap", "trap-notc"), default="hw")
    p_el2.add_argument("--ram-base", help="RAM base hex (default 0x40000000 for tcg-el2, 0x800000000 for watari-aic)")
    p_el2.add_argument("--guest-addr", help="EDK2 loader address hex (default ram-base + 0x280000)")
    p_el2.add_argument("--wel2-args", default="", help="Extra kernel cmdline args for wel2.bin")
    p_el2.add_argument("--disk", help="Optional raw disk image (CoW cloned) attached via NVMe")
    p_el2.add_argument("--smp", type=int, default=4)
    p_el2.add_argument("--memory", default="2G")
    p_el2.add_argument("--screendump", action="store_true", help="Attach ramfb and capture QMP screendumps")
    p_el2.add_argument("--shot-interval", type=float, default=10.0)
    p_el2.add_argument("--marker", action="append", default=[], help="Custom serial marker (repeatable)")
    p_el2.add_argument("--run-full-timeout", action="store_true", help="Do not stop early once markers are hit")
    p_el2.add_argument("--timeout", type=float, default=45.0)
    p_el2.add_argument("--label", default=None)

    # readiness
    p_rdy = sub.add_parser("readiness", help="Inspect Parallels & Tier 1 Windows ARM64 driver cross-compile readiness")
    p_rdy.add_argument("--run-wdk-probe", action="store_true", help="Build and verify bench/wdk_probe PE32+ ARM64 .sys")

    return ap


def main() -> int:
    ap = build_parser()
    args = ap.parse_args()
    if args.command == "hvf-winram":
        return run_hvf_winram(args)
    if args.command == "el2-chain":
        return run_el2_chain(args)
    if args.command == "readiness":
        return run_readiness(args)
    ap.error(f"Unknown command: {args.command}")
    return 2


if __name__ == "__main__":
    sys.exit(main())

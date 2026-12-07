#!/usr/bin/env python3
"""
Unattended Windows 11 ARM64 installation in QEMU HVF (Apple Silicon native speed).

Creates a fresh thin 40 GiB qcow2 disk (/Volumes/w11-dev/images/win11-arm64-installed.qcow2),
boots QEMU HVF with edk2-aarch64-code.fd + persistent win11-installed-vars.fd + swtpm TPM 2.0
+ Windows 11 ARM64 ISO + autounattend.iso, automatically presses a key at UEFI CD boot,
captures periodic QMP PNG screenshots every 20s, monitors serial output and framebuffer
transitions, and waits for clean ACPI poweroff (triggered by FirstLogonCommands after
desktop readiness & serial beacon).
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

# Import shared QMP screenshot helper from bench/
BENCH_DIR = Path(__file__).resolve().parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from qmp_screen import QmpClient, QmpError, capture_screenshot  # noqa: E402

W11_DEV = Path("/Volumes/w11-dev")
W11_IMAGES = W11_DEV / "images"
W11_RUNS = W11_DEV / "runs"

QEMU_STOCK = Path("/opt/homebrew/bin/qemu-system-aarch64")
QEMU_IMG = Path("/opt/homebrew/bin/qemu-img")
SWTPM_BIN = Path("/opt/homebrew/bin/swtpm")
DEFAULT_EDK2_CODE = Path("/opt/homebrew/share/qemu/edk2-aarch64-code.fd")

DEFAULT_WIN11_ISO = W11_IMAGES / "Windows11_Client_arm64_en-us_26300_9457.iso"
DEFAULT_AUTOUNATTEND_ISO = W11_IMAGES / "autounattend.iso"
DEFAULT_TARGET_DISK = W11_IMAGES / "win11-arm64-installed.qcow2"

ANSI_RE = re.compile(r"\x1b\[[0-9;?=]*[A-Za-z]")


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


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


def terminate_proc(proc: subprocess.Popen[Any] | None, wait_sec: float = 10.0) -> None:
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


def qmp_send_key(qmp: QmpClient, qcode: str) -> None:
    qmp.execute("send-key", {"keys": [{"type": "qcode", "data": qcode}]})


def disk_usage_info(disk_path: Path) -> dict[str, Any]:
    info: dict[str, Any] = {"path": str(disk_path), "exists": disk_path.exists()}
    if not disk_path.exists():
        return info
    st = disk_path.stat()
    info["file_bytes"] = st.st_size
    info["file_mib"] = round(st.st_size / (1024 * 1024), 2)
    info["allocated_bytes"] = st.st_blocks * 512
    info["allocated_mib"] = round((st.st_blocks * 512) / (1024 * 1024), 2)
    res = subprocess.run(
        [str(QEMU_IMG), "info", "--output=json", str(disk_path)],
        capture_output=True,
        text=True,
        timeout=15,
    )
    if res.returncode == 0:
        try:
            qinfo = json.loads(res.stdout)
            info["virtual_size"] = qinfo.get("virtual-size")
            info["actual_size"] = qinfo.get("actual-size")
            info["format"] = qinfo.get("format")
        except json.JSONDecodeError:
            pass
    return info


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Unattended Windows 11 ARM64 installation in QEMU HVF"
    )
    ap.add_argument("--iso", type=Path, default=DEFAULT_WIN11_ISO)
    ap.add_argument("--unattend-iso", type=Path, default=DEFAULT_AUTOUNATTEND_ISO)
    ap.add_argument("--disk", type=Path, default=DEFAULT_TARGET_DISK)
    ap.add_argument("--disk-size", default="40G", help="Thin qcow2 virtual size (default 40G)")
    ap.add_argument("--smp", type=int, default=8)
    ap.add_argument("--memory", default="8G")
    ap.add_argument("--shot-interval", type=float, default=20.0)
    ap.add_argument("--timeout", type=float, default=720.0, help="Max install timeout in seconds (default 720s = 12 min)")
    ap.add_argument("--keep-existing-disk", action="store_true", help="Reuse existing target qcow2 instead of recreating")
    ap.add_argument("--label", default="win11-install")
    args = ap.parse_args()

    for label, p in [
        ("QEMU stock", QEMU_STOCK),
        ("qemu-img", QEMU_IMG),
        ("swtpm", SWTPM_BIN),
        ("EDK2 code FD", DEFAULT_EDK2_CODE),
        ("Windows 11 ISO", args.iso),
        ("autounattend.iso", args.unattend_iso),
    ]:
        if not p.exists():
            print(f"ERROR: {label} not found: {p}", file=sys.stderr)
            return 2

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = W11_RUNS / f"{args.label}-{stamp}"
    shots_dir = run_dir / "screenshots"
    shots_dir.mkdir(parents=True, exist_ok=True)

    # Create fresh thin 40 GiB qcow2 disk unless --keep-existing-disk
    if not args.keep_existing_disk or not args.disk.exists():
        args.disk.parent.mkdir(parents=True, exist_ok=True)
        if args.disk.exists():
            args.disk.unlink()
        res = subprocess.run(
            [str(QEMU_IMG), "create", "-f", "qcow2", str(args.disk), args.disk_size],
            capture_output=True,
            text=True,
            check=False,
        )
        if res.returncode != 0:
            print(f"ERROR: qemu-img create failed: {res.stderr or res.stdout}", file=sys.stderr)
            return 2
        print(f"Created thin qcow2 disk: {args.disk} ({args.disk_size})", flush=True)

    # Persistent 64 MiB UEFI variable store for this install (kept in run_dir so
    # install reboots preserve UEFI BootOrder & Windows Boot Manager NVRAM entry)
    vars_fd = run_dir / "win11-installed-vars.fd"
    vars_fd.write_bytes(b"\x00" * (64 * 1024 * 1024))

    sock_dir = Path(tempfile.mkdtemp(prefix="w11inst_"))
    qmp_sock = sock_dir / "qmp.sock"
    serial_log = run_dir / "serial.log"

    swtpm_proc: subprocess.Popen[Any] | None = None
    qemu_proc: subprocess.Popen[Any] | None = None
    qmp: QmpClient | None = None

    t0 = time.monotonic()
    shots: list[dict[str, Any]] = []
    milestones: dict[str, float] = {}
    qmp_errors: list[str] = []
    boot_cycles = 0
    timed_out = False
    clean_poweroff = False
    serial_beacon_seen = False

    try:
        swtpm_proc, tpm_sock = start_swtpm(run_dir, sock_dir)

        # Boot order: NVMe (bootindex=0) first, Windows ISO (bootindex=1) second.
        # On Boot 1 (blank NVMe), EDK2 falls through to ISO -> we press key -> Setup runs.
        # On Boot 2+ (after WinPE writes ESP), EDK2 boots directly from NVMe!
        cmd: list[str] = [
            str(QEMU_STOCK),
            "-name", f"w11-install-{stamp}",
            "-M", "virt,gic-version=3,highmem=on",
            "-accel", "hvf",
            "-cpu", "host",
            "-smp", str(args.smp),
            "-m", args.memory,
            "-drive", f"if=pflash,format=raw,readonly=on,file={DEFAULT_EDK2_CODE}",
            "-drive", f"if=pflash,format=raw,file={vars_fd}",
            "-drive", f"if=none,id=nvme0,file={args.disk},format=qcow2,cache=writeback,discard=unmap",
            "-device", "nvme,serial=W11ASIDEV0,drive=nvme0,bootindex=0",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-tablet,bus=xhci.0",
            "-drive", f"if=none,id=cd0,format=raw,media=cdrom,readonly=on,file={args.iso}",
            "-device", "usb-storage,bus=xhci.0,drive=cd0,bootindex=1",
            "-drive", f"if=none,id=cd1,format=raw,media=cdrom,readonly=on,file={args.unattend_iso}",
            "-device", "usb-storage,bus=xhci.0,drive=cd1",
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
        print(f"Run dir: {run_dir}", flush=True)
        print(f"Launching QEMU HVF ({args.smp} vCPUs, {args.memory} RAM)...", flush=True)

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
        cd_boot_key_sent = 0
        next_key_at = t0 + 2.0
        beacon_shot_taken = False

        while True:
            now = time.monotonic()
            elapsed = now - t0

            # Read new serial output
            if serial_log.exists():
                with open(serial_log, "r", errors="replace") as f:
                    f.seek(read_pos)
                    chunk = f.read()
                    read_pos = f.tell()
                if chunk:
                    clean = strip_ansi(chunk)
                    serial_accum += clean

                    # Count UEFI firmware boot cycles
                    uefi_hits = serial_accum.count("UEFI firmware (version")
                    if uefi_hits > boot_cycles:
                        boot_cycles = uefi_hits
                        milestones[f"uefi_boot_{boot_cycles}"] = round(elapsed, 2)
                        print(f"[{elapsed:6.1f}s] Milestone: UEFI boot cycle #{boot_cycles}", flush=True)

                    if "cd_bds_started" not in milestones and "BdsDxe: starting Boot" in serial_accum:
                        milestones["cd_bds_started"] = round(elapsed, 2)
                        print(f"[{elapsed:6.1f}s] Milestone: BdsDxe started Boot entry", flush=True)

                    if "winpe_loading" not in milestones and "Loading files..." in serial_accum:
                        milestones["winpe_loading"] = round(elapsed, 2)
                        print(f"[{elapsed:6.1f}s] Milestone: Windows Setup Loading files...", flush=True)

                    if "ASIWIN_DESKTOP_READY" in serial_accum and not serial_beacon_seen:
                        serial_beacon_seen = True
                        milestones["asiwin_desktop_ready"] = round(elapsed, 2)
                        print(f"[{elapsed:6.1f}s] Milestone: ASIWIN_DESKTOP_READY serial beacon!", flush=True)

            # On Boot 1 only, press ret/spc repeatedly between t=2s and t=18s to
            # clear "Press any key to boot from CD or DVD..."
            if boot_cycles <= 1 and elapsed < 18.0 and now >= next_key_at:
                try:
                    key = "spc" if (cd_boot_key_sent % 2 == 0) else "ret"
                    qmp_send_key(qmp, key)
                    cd_boot_key_sent += 1
                    if cd_boot_key_sent == 1:
                        milestones["cd_boot_key_sent"] = round(elapsed, 2)
                        print(f"[{elapsed:6.1f}s] Sent QMP key '{key}' for CD boot prompt", flush=True)
                except QmpError as exc:
                    qmp_errors.append(f"send-key t={elapsed:.1f}s: {exc}")
                next_key_at = now + 1.0

            # Capture an immediate extra screenshot when serial beacon hits
            take_now = (serial_beacon_seen and not beacon_shot_taken) or (now >= next_shot_at)
            if take_now and qmp is not None and qemu_proc.poll() is None:
                shot_idx += 1
                shot_png = shots_dir / f"shot-{shot_idx:04d}.png"
                try:
                    info = capture_screenshot(qmp, shot_png, keep_ppm=False, wake_key=False)
                    info["shot_index"] = shot_idx
                    info["elapsed_seconds"] = round(time.monotonic() - t0, 2)
                    info["boot_cycle"] = boot_cycles
                    dinfo = disk_usage_info(args.disk)
                    info["disk_mib"] = dinfo.get("file_mib", 0.0)
                    shots.append(info)
                    if serial_beacon_seen and not beacon_shot_taken:
                        beacon_shot_taken = True
                    print(
                        f"[{info['elapsed_seconds']:6.1f}s] shot-{shot_idx:04d}.png "
                        f"boot#{boot_cycles} disk={info['disk_mib']:.1f}MiB "
                        f"{info['width']}x{info['height']} non_black={info['non_black_ratio']*100:.1f}% "
                        f"luma={info['mean_luma']:.1f} colors={info['unique_quantized_colors']} "
                        f"state={info['screen_state']} sha={info['sha256']}",
                        flush=True,
                    )
                except (QmpError, RuntimeError, ValueError, OSError) as exc:
                    qmp_errors.append(f"shot t={elapsed:.1f}s: {exc}")
                next_shot_at = time.monotonic() + float(args.shot_interval)

            if qemu_proc.poll() is not None:
                rc = qemu_proc.returncode
                print(f"[{elapsed:6.1f}s] QEMU exited cleanly with rc={rc}", flush=True)
                if rc == 0:
                    clean_poweroff = True
                    milestones["clean_poweroff"] = round(elapsed, 2)
                break

            if elapsed >= float(args.timeout):
                timed_out = True
                print(f"[{elapsed:6.1f}s] Reached timeout ({args.timeout}s), stopping QEMU", flush=True)
                # Try graceful ACPI powerdown first so NTFS/qcow2 flushes cleanly
                try:
                    if qmp is not None:
                        qmp.execute("system_powerdown")
                        qemu_proc.wait(timeout=15.0)
                except Exception:
                    pass
                break

            time.sleep(0.25)
    finally:
        if qmp is not None:
            qmp.close()
        terminate_proc(qemu_proc)
        terminate_proc(swtpm_proc)
        shutil.rmtree(sock_dir, ignore_errors=True)

    elapsed_total = round(time.monotonic() - t0, 2)
    final_disk = disk_usage_info(args.disk)
    disk_gb = final_disk.get("file_mib", 0.0) / 1024.0
    # Installation succeeded if clean ACPI poweroff happened after >=2 boot cycles
    # AND disk grew substantially (> 5 GiB written for Windows 11 ARM64)
    install_complete = bool(
        clean_poweroff
        and boot_cycles >= 2
        and final_disk.get("file_mib", 0.0) >= 5000.0
    )

    result: dict[str, Any] = {
        "bench": "win11-install-hvf",
        "run_dir": str(run_dir),
        "iso": str(args.iso),
        "unattend_iso": str(args.unattend_iso),
        "target_disk": str(args.disk),
        "vars_fd": str(vars_fd),
        "smp": args.smp,
        "memory": args.memory,
        "elapsed_seconds": elapsed_total,
        "boot_cycles": boot_cycles,
        "clean_poweroff": clean_poweroff,
        "serial_beacon_seen": serial_beacon_seen,
        "install_complete": install_complete,
        "timed_out": timed_out,
        "disk_info": final_disk,
        "disk_gib": round(disk_gb, 2),
        "milestones": milestones,
        "screenshots_captured": len(shots),
        "screenshots_dir": str(shots_dir),
        "last_screenshot": shots[-1] if shots else None,
        "screenshots": shots,
        "qmp_errors": qmp_errors,
        "serial_log": str(serial_log),
        "returncode": qemu_proc.returncode if qemu_proc else None,
    }

    res_path = run_dir / "result.json"
    res_path.write_text(json.dumps(result, indent=2) + "\n")
    print(f"\nInstall result artifact: {res_path}")
    summary = {k: v for k, v in result.items() if k != "screenshots"}
    print(json.dumps(summary, indent=2))
    return 0 if install_complete else 1


if __name__ == "__main__":
    sys.exit(main())

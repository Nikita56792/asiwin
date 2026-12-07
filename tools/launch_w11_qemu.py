#!/usr/bin/env python3
"""
Isolated, APFS Copy-on-Write QEMU Test Harness for Native Windows 11 ARM64 on Apple Silicon.
Follows the Wii U Cemu harness discipline:
  - Per-run APFS CoW (`cp -c`) disk/NVRAM snapshot isolation in /Volumes/w11-dev/runs/<run-id>/
  - Optional swtpm TPM 2.0 daemon bound strictly to the run directory (auto-cleaned on exit)
  - Real-time serial/UART log tailing with crash signature & milestone marker detection
  - Strict PID-only cleanup (never kills unrelated QEMU/UTM/Parallels processes)
  - Supports 4 emulation profiles:
      1) hvf        : Near-native Apple HVF acceleration (driver / UEFI / ACPI / Windows testing)
      2) tcg-el2    : Full ARM64 EL2 emulation (Watari EL2 / m1n1 hypervisor + EDK2 + Windows)
      3) watari-aic : Custom Watari QEMU (AICv1 + >4 GiB ram-base=0x800000000 + GICv3 ICH_*)
      4) sptm-aic   : Custom QEMU-SPTM (Apple AICv1/AICv2 + apple-aic-virt / darwin SPTM)
  - Optional --gdb to expose GDB stub on tcp::1234 for `aarch64-elf-gdb`
  - Structured result.json + serial.log per run
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

W11_DEV = Path("/Volumes/w11-dev")
QEMU_BINS = {
    "hvf": Path("/opt/homebrew/bin/qemu-system-aarch64"),
    "tcg-el2": Path("/opt/homebrew/bin/qemu-system-aarch64"),
    "watari-aic": W11_DEV / "qemu/watari-build/qemu-system-aarch64",
    "sptm-aic": W11_DEV / "qemu/sptm-build/qemu-system-aarch64",
}
DEFAULT_EDK2_CODE = Path("/opt/homebrew/share/qemu/edk2-aarch64-code.fd")

CRASH_SIGNATURES = (
    "*** STOP:",
    "BUGCHECK",
    "HAL_INITIALIZATION_FAILED",
    "CRITICAL_PROCESS_DIED",
    "PANIC:",
    "ASSERT [",
    "Synchronous Exception at",
    "Fatal error",
)


def cow_copy(src: Path, dst: Path) -> None:
    """Use APFS Copy-on-Write clone when possible, fallback to shutil.copy2."""
    res = subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True)
    if res.returncode != 0:
        shutil.copy2(src, dst)


def start_swtpm(run_dir: Path) -> tuple[subprocess.Popen, Path]:
    tpm_dir = run_dir / "swtpm"
    tpm_dir.mkdir(parents=True, exist_ok=True)
    sock = tpm_dir / "swtpm.sock"
    proc = subprocess.Popen(
        [
            "/opt/homebrew/bin/swtpm",
            "socket",
            "--tpm2",
            "--tpmstate", f"dir={tpm_dir}",
            "--ctrl", f"type=unixio,path={sock}",
        ],
        stdout=open(run_dir / "swtpm.log", "w"),
        stderr=subprocess.STDOUT,
    )
    for _ in range(50):
        if sock.exists():
            break
        time.sleep(0.05)
    return proc, sock


def build_qemu_cmd(args: argparse.Namespace, run_dir: Path, tpm_sock: Path | None) -> list[str]:
    qemu = QEMU_BINS[args.mode]
    if not qemu.exists():
        raise FileNotFoundError(f"QEMU binary for mode '{args.mode}' not found: {qemu}")

    cmd = [str(qemu), "-name", f"w11-{args.mode}"]

    if args.mode == "hvf":
        cmd += ["-M", "virt,gic-version=3,highmem=on", "-accel", "hvf", "-cpu", "host"]
    elif args.mode == "tcg-el2":
        cmd += ["-M", "virt,virtualization=on,gic-version=3,highmem=on", "-accel", "tcg,thread=multi", "-cpu", "max"]
    elif args.mode == "watari-aic":
        ram_base = args.ram_base or "0x800000000"
        cmd += [
            "-M", f"virt,virtualization=on,gic-version=3,aic=on,ram-base={ram_base},highmem=on",
            "-accel", "tcg,thread=multi",
            "-cpu", "max",
        ]
    elif args.mode == "sptm-aic":
        machine = args.machine or "apple-aic-virt"
        cmd += ["-M", machine, "-accel", "tcg", "-cpu", "max"]

    cmd += ["-smp", str(args.smp), "-m", args.memory]

    if args.kernel:
        cmd += ["-kernel", str(args.kernel)]
    if args.append:
        cmd += ["-append", args.append]
    if args.dtb:
        cmd += ["-dtb", str(args.dtb)]

    if args.bios:
        cmd += ["-bios", str(args.bios)]
    elif not args.kernel and args.mode in ("hvf", "tcg-el2"):
        # Standard UEFI pflash with isolated NVRAM vars
        code_src = Path(args.uefi_code) if args.uefi_code else DEFAULT_EDK2_CODE
        vars_dst = run_dir / "edk2-vars.fd"
        if args.uefi_vars:
            cow_copy(Path(args.uefi_vars), vars_dst)
        else:
            vars_dst.write_bytes(b"\x00" * (64 * 1024 * 1024))
        cmd += [
            "-drive", f"if=pflash,format=raw,readonly=on,file={code_src}",
            "-drive", f"if=pflash,format=raw,file={vars_dst}",
        ]

    if args.disk:
        src_disk = Path(args.disk)
        disk_run = run_dir / f"disk{src_disk.suffix}"
        if args.snapshot:
            cow_copy(src_disk, disk_run)
            disk_path = disk_run
        else:
            disk_path = src_disk
        fmt = "qcow2" if disk_path.suffix == ".qcow2" else "raw"
        cmd += [
            "-drive", f"if=none,id=nvme0,file={disk_path},format={fmt}",
            "-device", "nvme,serial=W11ASIDEV0,drive=nvme0",
        ]

    if args.iso:
        cmd += [
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd",
            "-device", "usb-tablet",
            "-drive", f"if=none,id=cd0,media=cdrom,readonly=on,file={args.iso}",
            "-device", "usb-storage,drive=cd0",
        ]

    if tpm_sock is not None:
        cmd += [
            "-chardev", f"socket,id=chrtpm,path={tpm_sock}",
            "-tpmdev", "emulator,id=tpm0,chardev=chrtpm",
            "-device", "tpm-tis-device,tpmdev=tpm0",
        ]

    serial_log = run_dir / "serial.log"
    cmd += ["-serial", f"file:{serial_log}"]
    qmp_sock = run_dir / "qmp.sock"
    cmd += ["-qmp", f"unix:{qmp_sock},server=on,wait=off"]

    if args.display:
        cmd += ["-device", "ramfb", "-display", "cocoa"]
    else:
        cmd += ["-display", "none"]

    if args.gdb:
        cmd += ["-gdb", f"tcp::{args.gdb_port}"]
        if args.gdb_wait:
            cmd += ["-S"]

    if args.trace:
        cmd += ["-d", args.trace, "-D", str(run_dir / "qemu-trace.log")]

    return cmd


def main() -> int:
    ap = argparse.ArgumentParser(description="Isolated QEMU test harness for Apple Silicon Windows 11 porting")
    ap.add_argument("--mode", choices=list(QEMU_BINS.keys()), required=True)
    ap.add_argument("--machine", help="Override -M machine for sptm-aic mode")
    ap.add_argument("--ram-base", help="RAM base for watari-aic mode (default 0x800000000)")
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--memory", default="4G")
    ap.add_argument("--kernel", help="ELF/Image kernel or EL2 binary (e.g. wel2.bin)")
    ap.add_argument("--append", help="Kernel/EL2 command line")
    ap.add_argument("--dtb", help="Device Tree Blob")
    ap.add_argument("--bios", help="Raw UEFI FD image via -bios")
    ap.add_argument("--uefi-code", help="EDK2 pflash code FD")
    ap.add_argument("--uefi-vars", help="EDK2 pflash vars FD (CoW cloned)")
    ap.add_argument("--disk", help="Guest NVMe disk image (raw or qcow2)")
    ap.add_argument("--no-snapshot", dest="snapshot", action="store_false", default=True, help="Write directly to --disk instead of APFS CoW snapshot")
    ap.add_argument("--iso", help="Attach Windows 11 ARM64 ISO over xHCI USB")
    ap.add_argument("--tpm", action="store_true", help="Attach isolated swtpm TPM 2.0")
    ap.add_argument("--display", action="store_true", help="Show Cocoa ramfb window")
    ap.add_argument("--gdb", action="store_true", help="Enable GDB stub")
    ap.add_argument("--gdb-port", type=int, default=1234)
    ap.add_argument("--gdb-wait", action="store_true", help="Pause CPU at reset (-S) waiting for GDB")
    ap.add_argument("--trace", help="QEMU -d trace flags (e.g. int,guest_errors)")
    ap.add_argument("--marker", action="append", default=[], help="Required serial log substring (repeatable)")
    ap.add_argument("--timeout", type=int, default=60, help="Seconds before terminating run")
    ap.add_argument("--label", default="run", help="Run folder prefix")
    args = ap.parse_args()

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    base_runs = (W11_DEV / "runs") if W11_DEV.exists() else Path(tempfile.gettempdir()) / "w11-runs"
    run_dir = base_runs / f"{args.label}-{args.mode}-{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)

    swtpm_proc = None
    tpm_sock = None
    qemu_proc = None
    t0 = time.monotonic()
    hit_markers: set[str] = set()
    crash_line: str | None = None
    timed_out = False

    try:
        if args.tpm:
            swtpm_proc, tpm_sock = start_swtpm(run_dir)

        cmd = build_qemu_cmd(args, run_dir, tpm_sock)
        (run_dir / "cmd.txt").write_text(" ".join(cmd) + "\n")

        # Prevent macOS App Nap from throttling background QEMU onto E-cores
        launch_cmd = ["caffeinate", "-i", "-d", "--"] + cmd
        qemu_proc = subprocess.Popen(
            launch_cmd,
            stdout=open(run_dir / "qemu-stdout.log", "w"),
            stderr=subprocess.STDOUT,
        )

        serial_log = run_dir / "serial.log"
        read_pos = 0
        while True:
            if serial_log.exists():
                with open(serial_log, "r", errors="replace") as f:
                    f.seek(read_pos)
                    chunk = f.read()
                    read_pos = f.tell()
                for line in chunk.splitlines():
                    for m in args.marker:
                        if m in line:
                            hit_markers.add(m)
                    for sig in CRASH_SIGNATURES:
                        if sig in line and crash_line is None:
                            crash_line = line
                if crash_line is not None:
                    break
                if args.marker and len(hit_markers) == len(args.marker):
                    break

            if qemu_proc.poll() is not None:
                break
            if time.monotonic() - t0 >= args.timeout:
                timed_out = True
                break
            time.sleep(0.1)
    finally:
        if qemu_proc is not None and qemu_proc.poll() is None:
            qemu_proc.send_signal(signal.SIGTERM)
            try:
                qemu_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                qemu_proc.kill()
        if swtpm_proc is not None and swtpm_proc.poll() is None:
            swtpm_proc.terminate()
            try:
                swtpm_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                swtpm_proc.kill()

    elapsed = round(time.monotonic() - t0, 2)
    missing_markers = [m for m in args.marker if m not in hit_markers]
    passed = (crash_line is None) and (not missing_markers) and (not timed_out or (bool(args.marker) and not missing_markers))

    result = {
        "mode": args.mode,
        "run_dir": str(run_dir),
        "elapsed_seconds": elapsed,
        "passed": passed,
        "timed_out": timed_out,
        "crash_line": crash_line,
        "hit_markers": sorted(hit_markers),
        "missing_markers": missing_markers,
        "returncode": qemu_proc.returncode if qemu_proc else None,
    }
    (run_dir / "result.json").write_text(json.dumps(result, indent=2))
    print(json.dumps(result, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())

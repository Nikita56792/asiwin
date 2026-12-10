#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Automated M4 USB-C Debug, Screenshot, Crash-Triage, and Auto-Recovery Loop.

Mirrors and extends the proven M2 bring-up automation loop for Apple M4 (T8132 / Mac16,13),
M4 Pro (T6040), and M4 Max (T6041):
  1. Auto-discovers /dev/cu.usbmodem*1 (proxy) and matching-prefix /dev/cu.usbmodem*3 (VLink),
     honoring ASIWIN_M1N1_DEV and ASIWIN_VLINK_DEV.
  2. Boots EDK2 UEFI (per-SoC ASI_WIN_EFI-{t8132,t6040,t6041}-hvc.fd resolved by m4_live_l2.py
     unless --efi is passed) in RAM while streaming HVC/EL2 logs to a timestamped evidence directory.
  3. Enforces wall-clock and TTY-silence hang watchdogs, terminates boot-uefi immediately on
     FATAL_PATTERNS (Guest SError, EL2/EL1 Exception, trapped PSCI RESET/OFF), concurrently polls
     VLink readiness (*3 via tools/asiwin_win_ctl.py ping), and supports optional --probe-interval
     periodic peeks via bringup/m2_win_inspect.py --all-cpus --crash-triage --hw30 --resume.
  4. Breaks into the running guest cleanly via lightweight m1n1 framed REQ_NOP (never raw 0x03
     which desyncs proxy framing, and never instantiating a 128 MiB ProxyUtils heap).
  5. Captures a 30-bit hardware PNG screenshot + structured EL1 / KiBugCheckData / multi-CPU
     crash triage JSON via bringup/m2_win_inspect.py.
  6. Automatically recovers back to a clean m1n1 USB-C proxy via exit-guest or cold-reboot
     (waiting for USB re-enumeration), supports --max-retries automatic recovery retries, or
     resumes seamlessly if --recover resume is selected.

STRICT SAFETY:
  - NEVER imports m1n1.setup or m1n1.hw.pmu (enforced by runtime sys.modules guard).
  - Never touches /dev/disk*, NVRAM, or macOS volumes.
  - Only communicates over /dev/cu.usbmodem* m1n1 proxy / VLink TTYs.

SPDX-License-Identifier: MIT
"""
from __future__ import annotations

import argparse
import datetime as dt
import glob
import json
import os
import queue
import re
import stat
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
BRINGUP_DIR = REPO_ROOT / "bringup"
TOOLS_DIR = REPO_ROOT / "tools"
M1N1_PROXY = Path("/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient")
M4_L2 = BRINGUP_DIR / "m4_live_l2.py"
WIN_INSPECT = BRINGUP_DIR / "m2_win_inspect.py"
WIN_CTL = TOOLS_DIR / "asiwin_win_ctl.py"
RUNS_ROOT = Path("/Volumes/w11-dev/runs")

HV_WIN_FLAG_ANS = 1 << 2          # 0x00004 (ANS2 NVMe)
HV_WIN_FLAG_POWER = 1 << 7        # 0x00080 (PEP0 / SMC0 / UCM0)
ASI_ACPI_AWFL_POWER = 1 << 17     # 0x20000 (ACPI AWFL POWER)
VLINK_ENABLE_FLAGS = HV_WIN_FLAG_POWER | ASI_ACPI_AWFL_POWER  # 0x20080

FATAL_PATTERNS = (
    re.compile(r"HV:\s*Guest SError", re.IGNORECASE),
    re.compile(r"HV WIN PSCI:.*RESET/OFF.*trapped", re.IGNORECASE),
    re.compile(r"HV:\s*Exception:", re.IGNORECASE),
    re.compile(r"Proxy callback without handler", re.IGNORECASE),
    re.compile(r"\[M4-L2b-EXC\]", re.IGNORECASE),
    re.compile(r"\*\*\*\s*STOP:", re.IGNORECASE),
    re.compile(r"HV watchdog:\s*bark!", re.IGNORECASE),
    re.compile(r"HV WIN FIQ STORM", re.IGNORECASE),
    re.compile(r"HV WIN IRQ STORM", re.IGNORECASE),
    re.compile(r"HV WIN UNHANDLED SYNC", re.IGNORECASE),
)


def _assert_no_m1n1_setup() -> None:
    """Hard runtime guard: m1n1.setup and m1n1.hw.pmu must NEVER be imported."""
    assert "m1n1.setup" not in sys.modules, "SAFETY VIOLATION: m1n1.setup must NEVER be imported"
    assert "m1n1.hw.pmu" not in sys.modules, "SAFETY VIOLATION: m1n1.hw.pmu must NEVER be imported"


_assert_no_m1n1_setup()


def assert_safe_tty(device: str) -> str:
    """Allow ONLY /dev/cu.usbmodem* m1n1 proxy / VLink TTYs; refuse disks, block devices, and built-in ports."""
    norm = os.path.normpath(device)
    if not norm.startswith("/dev/cu.usbmodem"):
        raise ValueError(
            f"REFUSED unsafe serial device {device!r}: only /dev/cu.usbmodem* m1n1 proxy TTYs are allowed"
        )
    name = os.path.basename(norm)
    lower = name.lower()
    if len(name) <= len("cu.usbmodem"):
        raise ValueError(f"REFUSED incomplete usbmodem device {device!r}")
    if any(bad in lower for bad in ("disk", "nvme", "rdisk", "null", "zero", "mem", "kmem")):
        raise ValueError(f"REFUSED unsafe device name {device!r}")
    if os.path.islink(norm):
        resolved = os.path.realpath(norm)
        if not resolved.startswith("/dev/cu.usbmodem"):
            raise ValueError(f"REFUSED symlinked device {device!r} -> {resolved!r}")
    if os.path.exists(norm):
        st = os.stat(norm)
        if stat.S_ISBLK(st.st_mode):
            raise ValueError(f"REFUSED block device {device!r}")
    return norm


def resolve_boot_flags(base_flags: int, enable_vlink: bool = False) -> int:
    """Resolve effective hv_win_init flags; --enable-vlink adds 0x20080 (POWER | AWFL_POWER)."""
    flags = int(base_flags)
    if enable_vlink:
        flags |= VLINK_ENABLE_FLAGS
    return flags


def discover_usbmodem_ports(
    ports: list[str] | None = None,
    *,
    explicit_proxy: str | None = None,
) -> tuple[str | None, str | None]:
    """Match `/dev/cu.usbmodem*1` (proxy) and same-prefix `*3` (VLink), honoring env overrides."""
    env_proxy = os.environ.get("ASIWIN_M1N1_DEV", "").strip() or None
    env_vlink = os.environ.get("ASIWIN_VLINK_DEV", "").strip() or None

    all_ports = sorted(ports) if ports is not None else sorted(glob.glob("/dev/cu.usbmodem*"))
    all_port_set = set(all_ports)

    min_name_len = len("cu.usbmodem") + 2  # at least 1 prefix char + 1 suffix digit
    proxy_candidates = [
        p for p in all_ports if p.endswith("1") and len(os.path.basename(p)) >= min_name_len
    ]
    vlink_candidates = {
        p for p in all_ports if p.endswith("3") and len(os.path.basename(p)) >= min_name_len
    }

    proxy: str | None
    if explicit_proxy:
        proxy = explicit_proxy
    elif env_proxy:
        proxy = env_proxy
    elif proxy_candidates:
        # Prefer a *1 proxy port that has a matching-prefix *3 VLink sibling
        paired = [p for p in proxy_candidates if (p[:-1] + "3") in vlink_candidates]
        proxy = paired[0] if paired else proxy_candidates[0]
    else:
        proxy = None

    vlink: str | None
    if env_vlink:
        vlink = env_vlink
    elif proxy and proxy.endswith("1"):
        sibling = proxy[:-1] + "3"
        vlink = sibling if sibling in all_port_set else None
    else:
        vlink = None

    return proxy, vlink


def wait_for_proxy_port(
    explicit_dev: str | None, timeout_s: float = 30.0
) -> tuple[str, str | None]:
    """Wait until the target `/dev/cu.usbmodem*1` proxy port appears and validate it."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        proxy, vlink = discover_usbmodem_ports(explicit_proxy=explicit_dev)
        if proxy and os.path.exists(proxy):
            safe_proxy = assert_safe_tty(proxy)
            safe_vlink = assert_safe_tty(vlink) if (vlink and os.path.exists(vlink)) else vlink
            return safe_proxy, safe_vlink
        time.sleep(0.25)
    raise TimeoutError(f"No m1n1 USB-C proxy port (*1) appeared within {timeout_s:.1f}s")


def _drain_serial_iface(iface: Any, settle_s: float = 0.05) -> None:
    dev = getattr(iface, "dev", None)
    if dev is None:
        return
    try:
        if hasattr(dev, "reset_input_buffer"):
            dev.reset_input_buffer()
        time.sleep(settle_s)
        while getattr(dev, "in_waiting", 0) > 0:
            dev.read(dev.in_waiting)
            time.sleep(0.02)
    except Exception:
        pass


def lightweight_proxy_nop(dev: str, timeout_s: float = 3.0) -> tuple[bool, str | None]:
    """Send lightweight m1n1 framed REQ_NOP via UartInterface without allocating ProxyUtils heap."""
    _assert_no_m1n1_setup()
    safe_dev = assert_safe_tty(dev)
    if str(M1N1_PROXY) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXY))
    from m1n1.proxy import EXC, START, UartInterface

    _assert_no_m1n1_setup()

    iface = None
    try:
        iface = UartInterface(device=safe_dev, debug=False)
        iface.dev.timeout = timeout_s
        for hv_code in range(1, 8):
            iface.set_handler(START.HV, hv_code, lambda *_a: None)
        for reason in (START.EXCEPTION, START.EXCEPTION_LOWER):
            for exc_code in (EXC.SYNC, EXC.IRQ, EXC.FIQ, EXC.SERROR):
                iface.set_handler(reason, exc_code, lambda *_a: None)
        _drain_serial_iface(iface, settle_s=0.05)
        iface.nop()
        return True, None
    except Exception as exc:
        return False, f"{type(exc).__name__}: {exc}"
    finally:
        try:
            if iface is not None and getattr(iface, "dev", None) is not None:
                iface.dev.close()
        except Exception:
            pass


def break_into_proxy(
    dev: str,
    retries: int = 3,
    errors_out: list[str] | None = None,
) -> bool:
    """Break cleanly into a running guest via m1n1 framed REQ_NOP (never raw 0x03)."""
    safe_dev = assert_safe_tty(dev)
    for attempt in range(1, retries + 1):
        ok, err = lightweight_proxy_nop(safe_dev, timeout_s=3.0)
        if ok:
            return True
        msg = f"attempt {attempt}: {err}"
        if errors_out is not None:
            errors_out.append(msg)
        print(f"[M4-DEBUG] proxy REQ_NOP break-in {msg}")
        time.sleep(0.4)
    return False


def recover_to_proxy(
    dev: str,
    mode: str,
    wait_port_s: float = 25.0,
    errors_out: list[str] | None = None,
) -> str:
    """Recover M4 back to a clean top-level m1n1 proxy (exit-guest -> fallback cold-reboot)."""
    safe_dev = assert_safe_tty(dev)
    py = sys.executable

    escalate_cold = False
    if mode in ("exit-guest", "auto"):
        print("[M4-DEBUG] Recovering via exit-guest...")
        try:
            res = subprocess.run(
                [py, str(M4_L2), "--dev", safe_dev, "exit-guest"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            if res.returncode == 0:
                time.sleep(0.4)
                ok, err = lightweight_proxy_nop(safe_dev, timeout_s=3.0)
                if ok:
                    print("[M4-DEBUG] Cleanly returned to top-level m1n1-m4 proxy (exit-guest).")
                    return "exit-guest"
                msg = f"post exit-guest nop failed: {err}"
                if errors_out is not None:
                    errors_out.append(msg)
                print(f"[M4-DEBUG] {msg}; escalating to cold-reboot.")
                escalate_cold = True
            else:
                msg = f"exit-guest rc={res.returncode}: {(res.stderr or res.stdout or '').strip()}"
                if errors_out is not None:
                    errors_out.append(msg)
                print(f"[M4-DEBUG] {msg}; escalating to cold-reboot.")
                escalate_cold = True
        except Exception as exc:
            msg = f"exit-guest exception: {type(exc).__name__}: {exc}"
            if errors_out is not None:
                errors_out.append(msg)
            print(f"[M4-DEBUG] {msg}; escalating to cold-reboot.")
            escalate_cold = True

    if mode in ("cold-reboot", "auto") or escalate_cold:
        print("[M4-DEBUG] Issuing cold-reboot back to fresh m1n1-m4 proxy...")
        cold_rc: int | None = None
        try:
            cold_res = subprocess.run(
                [py, str(M4_L2), "--dev", safe_dev, "cold-reboot", "--wait-timeout", str(wait_port_s)],
                capture_output=True,
                text=True,
                timeout=max(20.0, wait_port_s + 15.0),
            )
            cold_rc = cold_res.returncode
            if cold_rc != 0:
                msg = f"cold-reboot rc={cold_rc}: {(cold_res.stderr or cold_res.stdout or '').strip()}"
                if errors_out is not None:
                    errors_out.append(msg)
                print(f"[M4-DEBUG] {msg}")
        except Exception as exc:
            msg = f"cold-reboot subprocess note: {type(exc).__name__}: {exc}"
            if errors_out is not None:
                errors_out.append(msg)
            print(f"[M4-DEBUG] {msg}")

        new_dev, _ = wait_for_proxy_port(None, timeout_s=wait_port_s)
        ok, err = lightweight_proxy_nop(new_dev, timeout_s=3.0)
        if not ok:
            msg = f"post cold-reboot nop failed on {new_dev}: {err}"
            if errors_out is not None:
                errors_out.append(msg)
            raise RuntimeError(msg)
        if cold_rc not in (None, 0):
            raise RuntimeError(f"cold-reboot command failed with rc={cold_rc} (proxy {new_dev} still responsive)")
        print(f"[M4-DEBUG] M4 rebooted cleanly back into m1n1-m4 proxy on {new_dev}!")
        return f"cold-reboot:{new_dev}"

    return "none"


def poll_vlink_ping(vlink_dev: str, timeout_s: float = 2.5) -> dict[str, Any] | None:
    """Probe live Windows AsiWinAgent over VLink (*3) via tools/asiwin_win_ctl.py ping."""
    safe_vlink = assert_safe_tty(vlink_dev)
    if not WIN_CTL.is_file():
        return None
    try:
        res = subprocess.run(
            [
                sys.executable,
                str(WIN_CTL),
                "--dev",
                safe_vlink,
                "--json",
                "ping",
                "--timeout",
                f"{timeout_s:.1f}",
            ],
            capture_output=True,
            text=True,
            timeout=timeout_s + 3.0,
        )
        if res.returncode != 0:
            return None
        raw = (res.stdout or "").strip()
        start = raw.find("{")
        end = raw.rfind("}")
        if start != -1 and end > start:
            return json.loads(raw[start : end + 1])
        return {"ok": True}
    except Exception:
        return None


def _terminate_child(proc: subprocess.Popen[str], grace_s: float = 3.0) -> None:
    if proc.poll() is not None:
        return
    try:
        proc.terminate()
    except Exception:
        pass
    try:
        proc.wait(timeout=grace_s)
    except subprocess.TimeoutExpired:
        try:
            proc.kill()
        except Exception:
            pass
        try:
            proc.wait(timeout=2.0)
        except Exception:
            pass


def run_capture_and_triage(
    dev: str,
    run_dir: Path,
    *,
    profile: str,
    hw30: bool,
    native: bool,
    resume: bool,
    all_cpus: bool = True,
    prefix: str = "",
) -> dict[str, Any]:
    """Capture framebuffer PNG and structured EL1 / KiBugCheckData / multi-CPU crash triage."""
    safe_dev = assert_safe_tty(dev)
    py = sys.executable
    fb_png = run_dir / f"{prefix}screen.png"
    triage_json = run_dir / f"{prefix}triage.json"
    triage_txt = run_dir / f"{prefix}triage.txt"

    cmd = [
        py,
        str(WIN_INSPECT),
        "--dev",
        safe_dev,
        "--profile",
        profile,
        "--crash-triage",
        "--json",
        "--fb-out",
        str(fb_png),
    ]
    if all_cpus:
        cmd.append("--all-cpus")
    if hw30:
        cmd.append("--hw30")
    else:
        cmd.append("--no-hw30")
    if native:
        cmd.append("--native")
    if resume:
        cmd.append("--resume")

    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=90)
    except subprocess.TimeoutExpired as exc:
        return {
            "inspect_rc": -1,
            "inspect_error": f"m2_win_inspect timed out after {exc.timeout}s",
            "fb_png": str(fb_png) if (fb_png.is_file() and fb_png.stat().st_size > 0) else None,
            "triage_txt": str(triage_txt) if triage_txt.is_file() else None,
        }
    combined = (res.stdout or "") + ("\n" + res.stderr if res.stderr else "")
    triage_txt.write_text(combined, encoding="utf-8")

    parsed: dict[str, Any] = {
        "inspect_rc": res.returncode,
        "fb_png": str(fb_png) if fb_png.is_file() else None,
        "triage_txt": str(triage_txt),
    }
    if res.stderr and res.stderr.strip():
        parsed["inspect_stderr"] = res.stderr.strip()

    raw_out = (res.stdout or "").strip()
    start = raw_out.find("{")
    end = raw_out.rfind("}")
    if start != -1 and end > start:
        try:
            obj = json.loads(raw_out[start : end + 1])
            parsed["triage"] = obj
            triage_json.write_text(json.dumps(obj, indent=2) + "\n", encoding="utf-8")
        except Exception as exc:
            parsed["json_parse_error"] = str(exc)
    return parsed


def build_boot_cmd(args: argparse.Namespace, dev: str) -> list[str]:
    """Build the `m4_live_l2.py boot-uefi` command line with safe defaults and optional overrides."""
    safe_dev = assert_safe_tty(dev)
    effective_flags = resolve_boot_flags(args.flags, enable_vlink=getattr(args, "enable_vlink", False))
    boot_cmd = [
        sys.executable,
        str(M4_L2),
        "--dev",
        safe_dev,
        "boot-uefi",
        "--soc",
        args.soc,
        "--flags",
        hex(effective_flags),
        "--ram-gb",
        str(args.ram_gb),
        "--timeout",
        str(args.run_seconds),
        "--label",
        args.label,
    ]
    if args.efi:
        boot_cmd.extend(["--efi", str(args.efi)])
    if args.ans_uefi:
        boot_cmd.append("--ans-uefi")
    if args.enable_tpm:
        boot_cmd.append("--enable-tpm")
    if args.direct_fb:
        boot_cmd.append("--direct-fb")
    if args.winram:
        boot_cmd.extend(["--winram", str(args.winram)])
    if getattr(args, "reuse_winram", False):
        boot_cmd.append("--reuse-winram")
    if getattr(args, "no_smp", False):
        boot_cmd.append("--no-smp")
    if getattr(args, "tether_wdt", True):
        boot_cmd.append("--tether-wdt")
    if getattr(args, "mtp_fw", None):
        boot_cmd.extend(["--mtp-fw", str(args.mtp_fw)])
    return boot_cmd


def monitor_boot_session(
    boot_cmd: list[str],
    boot_log: Path,
    *,
    dev: str,
    vlink_dev: str | None,
    run_dir: Path,
    run_seconds: float,
    silence_timeout: float,
    probe_interval: float,
    profile: str,
    hw30: bool,
    native: bool,
    all_cpus: bool,
    has_winram: bool = False,
    poll_vlink: bool = True,
    stop_on_vlink: bool = False,
    vlink_poll_interval: float = 3.0,
) -> dict[str, Any]:
    """Stream `boot-uefi` output with fatal early-stop, hang watchdogs, VLink polling, and periodic peeks."""
    fatal_hits: list[str] = []
    peeks: list[dict[str, Any]] = []
    stop_reason = "completed"
    vlink_state: dict[str, Any] = {
        "ready": False,
        "dev": vlink_dev,
        "ping": None,
        "ready_elapsed_s": None,
    }
    vlink_stop = threading.Event()
    guest_started_evt = threading.Event()
    t_start = time.monotonic()

    def _vlink_worker() -> None:
        # Never open *3 (USB0 CDC pipe 1) concurrently with m4_live_l2.py's *1 EP0 open/upload:
        # wait until the EL1 guest has actually started before polling VLink.
        while not vlink_stop.is_set() and not guest_started_evt.is_set():
            vlink_stop.wait(0.25)
        while not vlink_stop.is_set():
            cur_vlink = vlink_state["dev"]
            if not cur_vlink:
                _, discovered_vlink = discover_usbmodem_ports(explicit_proxy=dev)
                if discovered_vlink and os.path.exists(discovered_vlink):
                    cur_vlink = discovered_vlink
                    vlink_state["dev"] = cur_vlink
            if cur_vlink and os.path.exists(cur_vlink):
                info = poll_vlink_ping(cur_vlink, timeout_s=2.0)
                if info is not None:
                    vlink_state["ready"] = True
                    vlink_state["ping"] = info
                    vlink_state["ready_elapsed_s"] = round(time.monotonic() - t_start, 2)
                    print(
                        f"[M4-DEBUG] VLink READY on {cur_vlink} after "
                        f"{vlink_state['ready_elapsed_s']}s: {info}"
                    )
                    return
            vlink_stop.wait(vlink_poll_interval)

    vlink_thread: threading.Thread | None = None
    if poll_vlink:
        vlink_thread = threading.Thread(target=_vlink_worker, daemon=True)
        vlink_thread.start()

    boot_rc: int | None = None
    guest_started_at: float | None = None
    last_output_at = t_start
    upload_slack = 420.0 if has_winram else 45.0
    wall_deadline = t_start + float(run_seconds) + upload_slack
    next_probe_at: float | None = None
    peek_idx = 0
    fatal_grace_deadline: float | None = None

    child_env = dict(os.environ)
    child_env["PYTHONUNBUFFERED"] = "1"
    try:
        with open(boot_log, "w", encoding="utf-8", errors="replace") as lf:
            proc = subprocess.Popen(
                boot_cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                bufsize=1,
                env=child_env,
            )
            assert proc.stdout is not None
            line_q: queue.Queue[str | None] = queue.Queue()

            def _reader() -> None:
                try:
                    assert proc.stdout is not None
                    for line in proc.stdout:
                        line_q.put(line)
                finally:
                    line_q.put(None)

            reader_thread = threading.Thread(target=_reader, daemon=True)
            reader_thread.start()

            eof_seen = False
            while not eof_seen:
                now = time.monotonic()
                if fatal_grace_deadline is not None and now >= fatal_grace_deadline:
                    _terminate_child(proc)
                    break
                if stop_on_vlink and vlink_state["ready"]:
                    stop_reason = "vlink_ready"
                    _terminate_child(proc)
                    break
                if now >= wall_deadline:
                    stop_reason = "wall_clock_timeout"
                    print(f"[M4-DEBUG] Wall-clock watchdog expired ({run_seconds}s); stopping boot-uefi.")
                    _terminate_child(proc)
                    break
                if (
                    silence_timeout > 0
                    and guest_started_at is not None
                    and (now - last_output_at) >= silence_timeout
                ):
                    stop_reason = "tty_silence_timeout"
                    print(
                        f"[M4-DEBUG] TTY silence watchdog expired ({silence_timeout:.1f}s with no output); "
                        "stopping boot-uefi for triage."
                    )
                    _terminate_child(proc)
                    break
                if (
                    probe_interval > 0
                    and next_probe_at is not None
                    and now >= next_probe_at
                ):
                    # Release *1 cleanly before invoking m2_win_inspect.py --resume so there is zero CDC contention!
                    _terminate_child(proc)
                    reader_thread.join(timeout=2.0)
                    eof_seen = True
                    break

                try:
                    item = line_q.get(timeout=0.25)
                except queue.Empty:
                    if proc.poll() is not None:
                        break
                    continue

                if item is None:
                    eof_seen = True
                    break

                last_output_at = time.monotonic()
                lf.write(item)
                lf.flush()

                if guest_started_at is None and "Starting EL1 guest" in item:
                    guest_started_at = last_output_at
                    guest_started_evt.set()
                    wall_deadline = min(wall_deadline, guest_started_at + float(run_seconds) + 5.0)
                    if probe_interval > 0:
                        next_probe_at = guest_started_at + float(probe_interval)

                if any(pat.search(item) for pat in FATAL_PATTERNS):
                    fatal_hits.append(item.strip())
                    print(f"[M4-DEBUG] FATAL/TRAP DETECTED: {item.strip()}")
                    if fatal_grace_deadline is None:
                        stop_reason = "fatal_pattern"
                        # Brief 0.5s grace window so ExcInfo register dump lines finish flushing
                        fatal_grace_deadline = time.monotonic() + 0.5

            _terminate_child(proc, grace_s=2.0)
            reader_thread.join(timeout=2.0)
            boot_rc = proc.returncode

        # Optional periodic peek loop (guest remains alive via EXC_RET_HANDLED=2 --resume)
        if (
            probe_interval > 0
            and guest_started_at is not None
            and stop_reason == "completed"
            and not fatal_hits
        ):
            guest_deadline = guest_started_at + float(run_seconds)
            while True:
                now = time.monotonic()
                if stop_on_vlink and vlink_state["ready"]:
                    stop_reason = "vlink_ready"
                    break
                if now >= guest_deadline:
                    break
                if next_probe_at is not None and now >= next_probe_at:
                    peek_idx += 1
                    print(f"[M4-DEBUG] Running periodic peek #{peek_idx} (with --resume)...")
                    peek_res = run_capture_and_triage(
                        dev,
                        run_dir,
                        profile=profile,
                        hw30=hw30,
                        native=native,
                        resume=True,
                        all_cpus=all_cpus,
                        prefix=f"peek_{peek_idx:02d}_",
                    )
                    peek_res["peek_index"] = peek_idx
                    peek_res["elapsed_s"] = round(time.monotonic() - t_start, 2)
                    peeks.append(peek_res)
                    kbd = (peek_res.get("triage") or {}).get("ki_bugcheck_data") or {}
                    if kbd.get("active"):
                        stop_reason = "peek_bugcheck_detected"
                        fatal_hits.append(
                            f"KiBugCheckData active in peek #{peek_idx}: "
                            f"{kbd.get('code_hex')} ({kbd.get('name')})"
                        )
                        print(f"[M4-DEBUG] {fatal_hits[-1]}")
                        break
                    next_probe_at = time.monotonic() + float(probe_interval)
                time.sleep(0.25)
    finally:
        vlink_stop.set()
        if vlink_thread is not None:
            vlink_thread.join(timeout=2.0)

    return {
        "boot_rc": boot_rc,
        "stop_reason": stop_reason,
        "fatal_hits": fatal_hits,
        "vlink_ready": bool(vlink_state["ready"]),
        "vlink_dev": vlink_state["dev"],
        "vlink_ping": vlink_state["ping"],
        "vlink_ready_elapsed_s": vlink_state["ready_elapsed_s"],
        "peeks": peeks,
    }


def _attempt_succeeded(attempt: dict[str, Any]) -> bool:
    if not attempt.get("proxy_ready"):
        return False
    if attempt.get("fatal_hits"):
        return False
    stop_reason = attempt.get("stop_reason", "")
    if stop_reason in ("fatal_pattern", "tty_silence_timeout", "peek_bugcheck_detected"):
        return False
    triage = (attempt.get("result") or {}).get("triage") or {}
    kbd = triage.get("ki_bugcheck_data") or {}
    if kbd.get("active"):
        return False
    return True


def run_single_attempt(
    args: argparse.Namespace,
    dev: str,
    vuart: str | None,
    attempt_dir: Path,
    *,
    is_final_allowed_attempt: bool,
) -> dict[str, Any]:
    """Execute one boot + monitor + break-in + triage + optional recovery attempt."""
    attempt_dir.mkdir(parents=True, exist_ok=True)
    boot_log = attempt_dir / "boot.log"

    if args.chainload:
        print(f"[M4-DEBUG] Hot-chainloading {args.chainload}...")
        cl = subprocess.run(
            [sys.executable, str(M4_L2), "--dev", dev, "chainload", "--macho", args.chainload],
            capture_output=True,
            text=True,
            timeout=45,
        )
        (attempt_dir / "chainload.log").write_text(cl.stdout + "\n" + cl.stderr, encoding="utf-8")
        if cl.returncode != 0:
            print(f"[M4-DEBUG] Chainload failed (rc={cl.returncode}):\n{cl.stderr}")
            return {
                "proxy_dev": dev,
                "vuart_dev": vuart,
                "run_dir": str(attempt_dir),
                "boot_log": str(boot_log),
                "chainload_rc": cl.returncode,
                "stop_reason": "chainload_failed",
                "fatal_hits": [f"chainload failed (rc={cl.returncode})"],
                "proxy_ready": False,
                "break_in_errors": [],
                "result": {"proxy_ready": False, "chainload_rc": cl.returncode},
            }
        dev, vuart = wait_for_proxy_port(None, timeout_s=15.0)

    boot_cmd = build_boot_cmd(args, dev)
    print(f"[M4-DEBUG] Launching UEFI/Windows ({args.run_seconds}s window): {' '.join(boot_cmd)}")
    mon = monitor_boot_session(
        boot_cmd,
        boot_log,
        dev=dev,
        vlink_dev=vuart,
        run_dir=attempt_dir,
        run_seconds=float(args.run_seconds),
        silence_timeout=float(args.silence_timeout),
        probe_interval=float(args.probe_interval),
        profile=args.profile,
        hw30=not args.no_hw30,
        native=args.native,
        all_cpus=args.all_cpus,
        has_winram=bool(args.winram),
        poll_vlink=not args.no_vlink_poll,
        stop_on_vlink=args.stop_on_vlink,
    )
    fatal_hits: list[str] = list(mon["fatal_hits"])
    print(
        f"[M4-DEBUG] Boot capture finished (rc={mon['boot_rc']}, "
        f"stop_reason={mon['stop_reason']}, fatal_hits={len(fatal_hits)}, "
        f"vlink_ready={mon['vlink_ready']})"
    )

    break_in_errors: list[str] = []
    proxy_ready = break_into_proxy(dev, retries=3, errors_out=break_in_errors)
    triage_result: dict[str, Any] = {
        "proxy_ready": proxy_ready,
        "break_in_errors": break_in_errors,
    }
    recovery_errors: list[str] = []

    if proxy_ready:
        healthy_stop = mon["stop_reason"] in ("completed", "vlink_ready")
        want_resume = (
            args.recover == "resume"
            and not fatal_hits
            and (is_final_allowed_attempt or healthy_stop)
        )
        psci_reset_trapped = any("RESET/OFF" in hit for hit in fatal_hits)
        triage_result.update(
            run_capture_and_triage(
                dev,
                attempt_dir,
                profile=args.profile,
                hw30=not args.no_hw30,
                native=args.native,
                resume=want_resume,
                all_cpus=(args.all_cpus and not psci_reset_trapped),
            )
        )
        if not want_resume and args.recover != "none":
            triage_result["recovery"] = recover_to_proxy(
                dev, args.recover, wait_port_s=args.wait_port, errors_out=recovery_errors
            )
    else:
        print(
            "[M4-DEBUG] WARNING: Guest did not yield to m1n1 framed REQ_NOP break-in "
            "(older m1n1-proxy.bin on disk or hard lock)."
        )
        triage_result["recovery"] = "needs_cold_reboot_or_power_cycle"
        if args.recover in ("cold-reboot", "auto"):
            try:
                triage_result["recovery"] = recover_to_proxy(
                    dev, "cold-reboot", wait_port_s=args.wait_port, errors_out=recovery_errors
                )
            except Exception as exc:
                recovery_errors.append(f"fallback cold-reboot failed: {type(exc).__name__}: {exc}")

    if recovery_errors:
        triage_result["recovery_errors"] = recovery_errors

    return {
        "proxy_dev": dev,
        "vuart_dev": mon.get("vlink_dev") or vuart,
        "vlink_dev": mon.get("vlink_dev") or vuart,
        "run_dir": str(attempt_dir),
        "boot_log": str(boot_log),
        "boot_rc": mon["boot_rc"],
        "stop_reason": mon["stop_reason"],
        "fatal_hits": fatal_hits,
        "vlink_ready": mon["vlink_ready"],
        "vlink_ping": mon["vlink_ping"],
        "vlink_ready_elapsed_s": mon["vlink_ready_elapsed_s"],
        "peeks": mon["peeks"],
        "proxy_ready": proxy_ready,
        "break_in_errors": break_in_errors,
        "result": triage_result,
    }


def run_debug_cycle(args: argparse.Namespace) -> int:
    _assert_no_m1n1_setup()
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = RUNS_ROOT / f"m4-debug-{args.label}-{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)
    summary_path = run_dir / "summary.json"

    dev, vuart = wait_for_proxy_port(args.dev, timeout_s=args.wait_port)
    effective_flags = resolve_boot_flags(args.flags, enable_vlink=getattr(args, "enable_vlink", False))
    print(
        f"[M4-DEBUG] Connected: proxy={dev} vlink={vuart} flags=0x{effective_flags:x} "
        f"run_dir={run_dir}"
    )

    max_retries = max(0, int(getattr(args, "max_retries", 0)))
    total_allowed = 1 + max_retries
    attempts: list[dict[str, Any]] = []

    for idx in range(total_allowed):
        attempt_num = idx + 1
        is_last = attempt_num == total_allowed
        attempt_dir = run_dir if total_allowed == 1 else (run_dir / f"attempt-{attempt_num}")
        if total_allowed > 1:
            print(f"[M4-DEBUG] === Attempt {attempt_num}/{total_allowed} ===")

        att = run_single_attempt(
            args,
            dev,
            vuart,
            attempt_dir,
            is_final_allowed_attempt=is_last,
        )
        att["attempt"] = attempt_num
        attempts.append(att)

        if _attempt_succeeded(att):
            break

        if not is_last:
            print(
                f"[M4-DEBUG] Attempt {attempt_num} did not finish cleanly "
                f"(stop_reason={att.get('stop_reason')}, proxy_ready={att.get('proxy_ready')}); "
                "recovering before retry..."
            )
            # If recovery was disabled or skipped on this attempt, force auto recovery before retrying
            rec = (att.get("result") or {}).get("recovery")
            if rec in (None, "none", "needs_cold_reboot_or_power_cycle"):
                retry_mode = args.recover if args.recover in ("exit-guest", "cold-reboot", "auto") else "auto"
                try:
                    rec = recover_to_proxy(dev, retry_mode, wait_port_s=args.wait_port)
                    att.setdefault("result", {})["retry_recovery"] = rec
                except Exception as exc:
                    att.setdefault("result", {})["retry_recovery_error"] = f"{type(exc).__name__}: {exc}"
            dev, vuart = wait_for_proxy_port(args.dev, timeout_s=args.wait_port)

    final_att = attempts[-1]
    summary = {
        "timestamp": stamp,
        "proxy_dev": final_att["proxy_dev"],
        "vuart_dev": final_att["vuart_dev"],
        "vlink_dev": final_att.get("vlink_dev"),
        "run_dir": str(run_dir),
        "boot_log": final_att["boot_log"],
        "effective_flags": hex(effective_flags),
        "stop_reason": final_att.get("stop_reason"),
        "fatal_hits": final_att.get("fatal_hits", []),
        "vlink_ready": final_att.get("vlink_ready", False),
        "vlink_ping": final_att.get("vlink_ping"),
        "peeks": final_att.get("peeks", []),
        "break_in_errors": final_att.get("break_in_errors", []),
        "total_attempts": len(attempts),
        "attempts": attempts,
        "result": final_att["result"],
    }
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f"[M4-DEBUG] Summary written to {summary_path}")
    print(json.dumps(summary, indent=2))
    return 0 if final_att.get("proxy_ready") else 2


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Automated M4 USB-C boot, screenshot, crash-triage, VLink poll, and recovery loop."
    )
    ap.add_argument("--dev", default=None, help="Explicit /dev/cu.usbmodem*1 proxy port (default: auto-discover)")
    ap.add_argument("--soc", default="t8132", choices=("auto", "t8132", "t6040", "t6040-12c", "t6041", "t6041-14c"))
    ap.add_argument("--profile", default="mac16_13", help="Display profile for m2_win_inspect.py (default: mac16_13)")
    ap.add_argument("--efi", default=None, help="Optional UEFI .fd override (default: delegate per-SoC resolution to m4_live_l2.py)")
    ap.add_argument("--chainload", default=None, help="Optional m1n1.bin / m1n1.macho to hot-chainload before boot-uefi")
    ap.add_argument("--winram", default=None, help="Optional winram.img path")
    ap.add_argument("--mtp-fw", default=None, help="Optional MTP trackpad firmware blob (HIDF or CBOR) for m4_live_l2.py")
    ap.add_argument("--reuse-winram", action="store_true", help="Pass --reuse-winram through to m4_live_l2.py")
    ap.add_argument("--flags", type=lambda s: int(s, 0), default=HV_WIN_FLAG_ANS, help="hv_win_init flags (default: 0x04 ANS)")
    ap.add_argument(
        "--enable-vlink",
        action="store_true",
        help="Add 0x20080 (HV_WIN_FLAG_POWER | ASI_ACPI_AWFL_POWER) to hv_win_init flags",
    )
    ap.add_argument("--ans-uefi", action="store_true", default=True)
    ap.add_argument("--no-ans-uefi", dest="ans_uefi", action="store_false")
    ap.add_argument("--enable-tpm", action="store_true", default=True)
    ap.add_argument("--no-enable-tpm", dest="enable_tpm", action="store_false")
    ap.add_argument(
        "--no-smp",
        action="store_true",
        default=False,
        help="Forward --no-smp (HV_WIN_FLAG_NO_SMP = 0x04000000) for single-core runtime bisection",
    )
    ap.add_argument(
        "--tether-wdt",
        action="store_true",
        default=True,
        help="Forward --tether-wdt (HV_WIN_FLAG_TETHER_WDT = 0x08000000) dedicated watchdog supervisor core (default: enabled)",
    )
    ap.add_argument(
        "--no-tether-wdt",
        dest="tether_wdt",
        action="store_false",
        help="Disable forwarding --tether-wdt dedicated watchdog supervisor core",
    )
    ap.add_argument("--direct-fb", action="store_true")
    ap.add_argument("--ram-gb", default="12")
    ap.add_argument("--run-seconds", type=int, default=35)
    ap.add_argument(
        "--silence-timeout",
        type=float,
        default=20.0,
        help="TTY silence hang watchdog in seconds after EL1 guest starts (0 disables; default: 20)",
    )
    ap.add_argument(
        "--probe-interval",
        type=float,
        default=0.0,
        help="Optional periodic peek interval in seconds via m2_win_inspect.py --all-cpus --crash-triage --hw30 --resume (0 disables)",
    )
    ap.add_argument("--no-vlink-poll", action="store_true", help="Disable concurrent *3 VLink ping polling")
    ap.add_argument("--stop-on-vlink", action="store_true", help="Stop boot window early once VLink ping succeeds")
    ap.add_argument("--all-cpus", action="store_true", default=False, help="Pass --all-cpus to m2_win_inspect.py (opt-in; skips hv_switch_cpu by default)")
    ap.add_argument("--no-all-cpus", dest="all_cpus", action="store_false", help="Inspect only current CPU in m2_win_inspect.py")
    ap.add_argument("--max-retries", type=int, default=0, help="Automatic exit-guest/cold-reboot retry count on failure (default: 0)")
    ap.add_argument("--wait-port", type=float, default=30.0)
    ap.add_argument("--no-hw30", action="store_true")
    ap.add_argument("--native", action="store_true")
    ap.add_argument("--recover", choices=("auto", "exit-guest", "cold-reboot", "resume", "none"), default="auto")
    ap.add_argument("--label", default="t8132-cycle")
    return ap


def main(argv: list[str] | None = None) -> int:
    _assert_no_m1n1_setup()
    args = build_parser().parse_args(argv)
    return run_debug_cycle(args)


if __name__ == "__main__":
    raise SystemExit(main())

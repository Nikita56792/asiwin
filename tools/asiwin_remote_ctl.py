#!/usr/bin/env python3
"""
AsiWin Installer — USB-C / Loopback Remote Telemetry & Control CLI

Host-side Python 3 (stdlib-only) controller for monitoring and driving
`AsiWin Installer.app` running on a target Apple Silicon Mac over a direct
USB-C / Thunderbolt link-local bridge (169.254.0.0/16, Bonjour `_asiwin-dev._tcp`)
or locally via `127.0.0.1:18421`.

Subcommands:
  discover    Discover running AsiWin bridges (endpoint file, Bonjour, USB-C ARP)
  status      Show hardware, disk, image, preflight, EL2 flags, and stage progress
  plan        List every planned command across all 6 stages
  watch       Stream live colorized trace events (`GET /events?since=...`)
  cmd         Send a control command (`POST /cmd`)
  pull-trace  Trigger remote trace export and download full JSON + LOG snapshot
"""

from __future__ import annotations

import argparse
import concurrent.futures
import datetime as dt
import json
import os
import re
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

DEFAULT_PORT = 18421
BONJOUR_TYPE = "_asiwin-dev._tcp"
ENDPOINT_METADATA_PATH = Path.home() / "Library" / "Logs" / "AsiWinInstaller" / "bridge-endpoint.json"

# ANSI color helpers
RESET = "\033[0m"
BOLD = "\033[1m"
DIM = "\033[2m"
COLORS = {
    "TRACE": "\033[90m",
    "DEBUG": "\033[36m",
    "CMD": "\033[1;34m",
    "STDOUT": "\033[37m",
    "STDERR": "\033[33m",
    "INFO": "\033[32m",
    "WARN": "\033[1;33m",
    "ERROR": "\033[1;31m",
    "ASSERT": "\033[1;35m",
    "PASS": "\033[32m",
    "BLOCKER": "\033[1;31m",
}


def use_color(no_color: bool = False) -> bool:
    return (not no_color) and sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def colorize(text: str, key: str, enabled: bool) -> str:
    if not enabled:
        return text
    code = COLORS.get(key, "")
    return f"{code}{text}{RESET}" if code else text


def fmt_gib(num_bytes: Optional[int]) -> str:
    if num_bytes is None:
        return "n/a"
    return f"{num_bytes / (1024 ** 3):.1f} GiB"


def fmt_human_bytes(num_bytes: Optional[int]) -> str:
    if num_bytes is None:
        return "n/a"
    if num_bytes >= 1024 ** 3:
        return f"{num_bytes / (1024 ** 3):.2f} GiB"
    if num_bytes >= 1024 ** 2:
        return f"{num_bytes / (1024 ** 2):.1f} MiB"
    if num_bytes >= 1024:
        return f"{num_bytes / 1024:.1f} KiB"
    return f"{num_bytes} B"


# MARK: - HTTP Client

class BridgeClientError(RuntimeError):
    def __init__(self, message: str, status_code: Optional[int] = None, payload: Any = None):
        super().__init__(message)
        self.status_code = status_code
        self.payload = payload


def read_local_endpoint_metadata() -> Optional[Dict[str, Any]]:
    try:
        if not ENDPOINT_METADATA_PATH.is_file():
            return None
        return json.loads(ENDPOINT_METADATA_PATH.read_text(encoding="utf-8"))
    except Exception:
        return None


def resolve_connection(args: argparse.Namespace) -> Tuple[str, int, Optional[str]]:
    host = getattr(args, "host", None) or os.environ.get("ASIWIN_HOST")
    port = getattr(args, "port", None)
    if port is None and os.environ.get("ASIWIN_PORT"):
        try:
            port = int(os.environ["ASIWIN_PORT"])
        except ValueError:
            port = None
    token = getattr(args, "token", None) or os.environ.get("ASIWIN_BRIDGE_TOKEN")

    meta = read_local_endpoint_metadata()
    if not host:
        host = "127.0.0.1"
        if meta:
            if port is None and isinstance(meta.get("port"), int):
                port = meta["port"]
            if not token and isinstance(meta.get("token"), str):
                token = meta["token"]

    if port is None:
        port = DEFAULT_PORT

    return host, int(port), token


def build_base_url(host: str, port: int) -> str:
    if ":" in host and not host.startswith("["):
        return f"http://[{host}]:{port}"
    return f"http://{host}:{port}"


def http_json(
    host: str,
    port: int,
    method: str,
    path: str,
    token: Optional[str] = None,
    body: Optional[Dict[str, Any]] = None,
    timeout: float = 5.0,
) -> Tuple[int, Any]:
    url = f"{build_base_url(host, port)}{path}"
    headers = {"Accept": "application/json"}
    if token:
        headers["X-AsiWin-Token"] = token

    data_bytes: Optional[bytes] = None
    if body is not None:
        data_bytes = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"

    req = urllib.request.Request(url, data=data_bytes, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            parsed = json.loads(raw) if raw.strip() else {}
            return resp.status, parsed
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", errors="replace")
        try:
            parsed = json.loads(raw) if raw.strip() else {"ok": False, "error": str(exc)}
        except json.JSONDecodeError:
            parsed = {"ok": False, "error": raw or str(exc)}
        return exc.code, parsed
    except (urllib.error.URLError, socket.timeout, TimeoutError, OSError) as exc:
        raise BridgeClientError(f"Cannot reach AsiWin bridge at {host}:{port}: {exc}") from exc


def probe_health(host: str, port: int, timeout: float = 0.6) -> Optional[Dict[str, Any]]:
    try:
        status, data = http_json(host, port, "GET", "/health", timeout=timeout)
        if status == 200 and isinstance(data, dict) and data.get("ok") is True:
            return data
    except BridgeClientError:
        pass
    return None


# MARK: - Discovery

def _run_bounded_command(cmd: List[str], timeout: float) -> str:
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        out, _ = proc.communicate(timeout=timeout)
        return out
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            out, _ = proc.communicate(timeout=0.5)
            return out
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate()
            return out


def discover_bonjour(timeout: float = 2.0) -> List[Tuple[str, int, str]]:
    """Browse `_asiwin-dev._tcp` via macOS `dns-sd` with a strict bounded timeout."""
    results: List[Tuple[str, int, str]] = []
    try:
        browse_out = _run_bounded_command(["dns-sd", "-B", BONJOUR_TYPE, "local."], timeout=timeout)
    except FileNotFoundError:
        return results

    instances: List[str] = []
    for line in browse_out.splitlines():
        if "Add" in line and BONJOUR_TYPE in line:
            parts = line.split(BONJOUR_TYPE, 1)
            if len(parts) == 2:
                name = parts[1].strip()
                if name and name not in instances:
                    instances.append(name)

    for inst in instances:
        try:
            lookup_out = _run_bounded_command(["dns-sd", "-L", inst, BONJOUR_TYPE, "local."], timeout=1.5)
        except FileNotFoundError:
            break
        match = re.search(r"can be reached at\s+([^\s:]+):(\d+)", lookup_out)
        if match:
            target_host = match.group(1).rstrip(".")
            target_port = int(match.group(2))
            results.append((target_host, target_port, f"bonjour:{inst}"))

    return results


def discover_usbc_link_local_peers() -> List[str]:
    """Extract 169.254.* link-local Thunderbolt/USB-C bridge peer IPs from `arp -a` and `ifconfig`."""
    local_link_ips = set()
    try:
        if_out = _run_bounded_command(["ifconfig"], timeout=2.0)
        for m in re.finditer(r"inet\s+(169\.254\.\d+\.\d+)", if_out):
            local_link_ips.add(m.group(1))
    except FileNotFoundError:
        pass

    peers: List[str] = []
    try:
        arp_out = _run_bounded_command(["arp", "-an"], timeout=2.0)
        for m in re.finditer(r"\((169\.254\.\d+\.\d+)\)", arp_out):
            ip = m.group(1)
            if ip not in local_link_ips and not ip.endswith(".255") and ip not in peers:
                peers.append(ip)
    except FileNotFoundError:
        pass

    return peers


def cmd_discover(args: argparse.Namespace) -> int:
    candidates: List[Tuple[str, int, str, Optional[str]]] = []

    # 1. Local endpoint metadata file
    meta = read_local_endpoint_metadata()
    if meta and isinstance(meta.get("port"), int):
        candidates.append(("127.0.0.1", int(meta["port"]), "endpoint-file", meta.get("token")))

    # 2. Local default port
    candidates.append(("127.0.0.1", DEFAULT_PORT, "loopback-default", None))

    # 3. Bonjour _asiwin-dev._tcp (bounded 2s timeout)
    for b_host, b_port, b_src in discover_bonjour(timeout=args.bonjour_timeout):
        candidates.append((b_host, b_port, b_src, None))

    # 4. USB-C / Thunderbolt 169.254.* link-local peers
    for peer_ip in discover_usbc_link_local_peers():
        candidates.append((peer_ip, DEFAULT_PORT, "usb-c-arp", None))

    # Deduplicate by (host, port) preserving earliest source & token
    dedup: Dict[Tuple[str, int], Tuple[str, Optional[str]]] = {}
    for host, port, source, tok in candidates:
        key = (host, port)
        if key not in dedup:
            dedup[key] = (source, tok)
        elif dedup[key][1] is None and tok is not None:
            dedup[key] = (dedup[key][0], tok)

    found: List[Dict[str, Any]] = []

    def _check(item: Tuple[Tuple[str, int], Tuple[str, Optional[str]]]) -> Optional[Dict[str, Any]]:
        (h, p), (src, tok) = item
        health = probe_health(h, p, timeout=0.8)
        if not health:
            return None
        return {
            "host": h,
            "port": p,
            "source": src,
            "model": health.get("model") or "unknown",
            "version": health.get("version") or "unknown",
            "isInstalling": health.get("isInstalling", False),
            "overallProgress": health.get("overallProgress", 0.0),
            "requiresToken": health.get("requiresToken", False),
            "hasLocalToken": bool(tok or health.get("token")),
        }

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        for res in pool.map(_check, dedup.items()):
            if res is not None:
                found.append(res)

    if args.json:
        print(json.dumps({"endpoints": found}, indent=2))
        return 0 if found else 1

    color = use_color(args.no_color)
    if not found:
        print("No active AsiWin Installer telemetry bridges discovered.")
        print(f"Checked: {ENDPOINT_METADATA_PATH}, Bonjour ({BONJOUR_TYPE}), USB-C 169.254.* ARP peers, 127.0.0.1:{DEFAULT_PORT}.")
        return 1

    header = f"Discovered {len(found)} AsiWin Installer bridge(s):"
    print(colorize(header, "INFO", color))
    for ep in found:
        pct = int(round(float(ep["overallProgress"]) * 100))
        state = f"INSTALLING ({pct}%)" if ep["isInstalling"] else "READY"
        print(
            f"  - {ep['host']}:{ep['port']}  "
            f"[{ep['source']}]  "
            f"model={ep['model']}  "
            f"version={ep['version']}  "
            f"state={state}"
        )
    return 0


# MARK: - Status & Plan

def cmd_status(args: argparse.Namespace) -> int:
    host, port, token = resolve_connection(args)
    status_code, data = http_json(host, port, "GET", "/status", token=token, timeout=args.timeout)
    if status_code != 200:
        print(f"Error ({status_code}): {data.get('error', data)}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(data, indent=2, ensure_ascii=False))
        return 0

    color = use_color(args.no_color)
    hw = data.get("hardware") or {}
    soc = hw.get("socProfile") or {}
    disk = hw.get("primaryContainer") or {}
    img = data.get("selectedImage") or {}
    opts = data.get("options") or {}
    plan = data.get("partitionPlan") or {}
    checks = data.get("preflightChecks") or []
    stages = data.get("stageStates") or []

    print(f"{BOLD if color else ''}=== AsiWin Installer Status ({host}:{port}) ==={RESET if color else ''}")
    print(f"Headline   : {data.get('statusHeadline', '')}")
    if data.get("lastErrorMessage"):
        print(colorize(f"Last Error : {data['lastErrorMessage']}", "ERROR", color))

    if hw:
        model = hw.get("modelIdentifier", "n/a")
        soc_name = soc.get("marketingName", hw.get("cpuBrand", "n/a"))
        soc_id = soc.get("socId", "n/a")
        serial = hw.get("serialNumber", "n/a")
        macos = f"{hw.get('macOSVersion', '?')} ({hw.get('macOSBuild', '?')})"
        ram = fmt_gib(hw.get("ramBytes"))
        power = "AC" if hw.get("onACPower") else "Battery"
        if hw.get("batteryPercent") is not None:
            power += f" ({hw['batteryPercent']}%)"
        print(f"Mac / SoC  : {model} | {soc_name} ({soc_id}) | Serial={serial}")
        print(f"OS / RAM   : macOS {macos} | RAM={ram} | SIP={hw.get('sipStatus', '?')} | Power={power}")
    else:
        print("Mac / SoC  : not scanned yet (run `cmd refresh`)")

    if disk:
        print(
            f"Disk APFS  : {disk.get('containerDisk')} ({disk.get('apfsPhysicalStore')}) "
            f"total={fmt_gib(disk.get('totalBytes'))} free={fmt_gib(disk.get('freeBytes'))}"
        )
    if plan:
        auto_tag = "auto" if plan.get("isAutoSelected") else "custom"
        print(
            f"Partition  : WIN11={fmt_gib(plan.get('win11Bytes'))} ({auto_tag}), "
            f"WINESP={fmt_human_bytes(plan.get('winEspBytes'))}, "
            f"macOS free after={fmt_gib(plan.get('macOSRemainingFreeBytes'))}"
        )

    if img:
        arm_tag = "ARM64 OK" if img.get("isARM64Verified") else "ARM64 UNVERIFIED"
        print(
            f"Image      : {img.get('fileName')} [{img.get('kind')}] "
            f"{fmt_human_bytes(img.get('fileSizeBytes'))} ({arm_tag})"
        )
    else:
        print("Image      : none selected")

    enabled_flags = [
        name
        for key, name in [
            ("enableTPM2", "TPM2"),
            ("enableHardwareTSO", "HW-TSO"),
            ("enablePowerMMIO", "PowerMMIO"),
            ("enableAudioMMIO", "AudioMMIO"),
            ("enableCameraMMIO", "CameraMMIO"),
            ("enableExtDPPort1", "ExtDP1"),
            ("enableModernStandbyS0ix", "S0ix"),
        ]
        if opts.get(key)
    ]
    print(
        f"Mode / EL2 : {opts.get('mode', 'DRY-RUN')} | "
        f"el2Flags={data.get('el2FlagsHex', '0xF')} "
        f"[{', '.join(enabled_flags) if enabled_flags else 'base'}]"
    )

    pct = int(round(float(data.get("overallProgress", 0.0)) * 100))
    state_flags = []
    if data.get("isScanning"):
        state_flags.append("SCANNING")
    if data.get("isInstalling"):
        state_flags.append("INSTALLING")
    if data.get("installFinished"):
        state_flags.append("SUCCEEDED" if data.get("installSucceeded") else "FAILED")
    if not state_flags:
        state_flags.append("IDLE")
    print(
        f"Pipeline   : {' / '.join(state_flags)} | "
        f"progress={pct}% | activeStage={data.get('activeStage') or '-'} | "
        f"traces={data.get('traceCount', 0)}"
    )

    if checks:
        print("\nPreflight Checks:")
        for chk in checks:
            sev = chk.get("severity", "PASS")
            tag = colorize(f"[{sev:7s}]", sev, color)
            print(f"  {tag} {chk.get('title', '')}: {chk.get('detail', '')}")

    if stages:
        print("\nStages:")
        for st in stages:
            st_status = st.get("status", "pending").upper()
            st_pct = int(round(float(st.get("progress", 0.0)) * 100))
            dur = f" ({st['durationMs']}ms)" if st.get("durationMs") is not None else ""
            print(f"  - {st.get('stage', '?'):9s} {st_status:9s} {st_pct:3d}%{dur}  {st.get('detail', '')}")

    return 0


def cmd_plan(args: argparse.Namespace) -> int:
    host, port, token = resolve_connection(args)
    status_code, data = http_json(host, port, "GET", "/plan", token=token, timeout=args.timeout)
    if status_code != 200:
        print(f"Error ({status_code}): {data.get('error', data)}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(data, indent=2, ensure_ascii=False))
        return 0

    color = use_color(args.no_color)
    if not data:
        print("Execution plan is empty (run `cmd refresh` or select an image first).")
        return 0

    print(f"{BOLD if color else ''}=== Planned Commands ({len(data)}) ==={RESET if color else ''}")
    current_stage: Optional[str] = None
    for idx, item in enumerate(data, start=1):
        stage = item.get("stage", "UNKNOWN")
        if stage != current_stage:
            current_stage = stage
            print(colorize(f"\n[{stage}]", "CMD", color))
        tag = colorize("DESTRUCTIVE", "WARN", color) if item.get("destructive") else colorize("READ-ONLY", "INFO", color)
        root_tag = " [ROOT]" if item.get("requiresRoot") else ""
        print(f"  {idx:2d}. [{tag}]{root_tag} {item.get('description', '')}")
        print(f"      {item.get('renderedCommandLine', '')}")
    return 0


# MARK: - Watch (Live Streaming Tail)

def format_trace_entry(entry: Dict[str, Any], color: bool) -> str:
    ts = str(entry.get("timestamp", ""))
    if "T" in ts:
        ts = ts.split("T", 1)[1].rstrip("Z")
    elapsed = int(entry.get("elapsedMs", 0))
    level = str(entry.get("level", "INFO")).upper()
    stage = str(entry.get("stage", "PREFLIGHT")).upper()
    msg = str(entry.get("message", ""))

    lvl_str = colorize(f"{level:6s}", level, color)
    line = f"[{ts}] [+{elapsed:07d}ms] [{lvl_str}] [{stage:9s}] {msg}"
    if entry.get("command"):
        line += f" | cmd={entry['command']}"
    if entry.get("exitCode") is not None:
        line += f" | rc={entry['exitCode']}"
    return line


def cmd_watch(args: argparse.Namespace) -> int:
    host, port, token = resolve_connection(args)
    color = use_color(args.no_color)
    cursor = max(0, int(args.since))
    interval = max(0.05, float(args.interval))
    poll_count = 0

    try:
        while True:
            status_code, data = http_json(
                host,
                port,
                "GET",
                f"/events?since={cursor}",
                token=token,
                timeout=args.timeout,
            )
            if status_code != 200:
                print(f"Error ({status_code}): {data.get('error', data)}", file=sys.stderr)
                return 1

            entries = data.get("entries") or []
            for entry in entries:
                print(format_trace_entry(entry, color), flush=True)

            next_idx = data.get("nextIndex")
            if isinstance(next_idx, int):
                cursor = next_idx

            if args.until_done:
                poll_count += 1
                if poll_count % 2 == 0 or not entries:
                    st_code, st_data = http_json(host, port, "GET", "/status", token=token, timeout=args.timeout)
                    if st_code == 200 and st_data.get("installFinished") and not st_data.get("isInstalling"):
                        # Drain any final events written right before finish
                        f_code, f_data = http_json(
                            host,
                            port,
                            "GET",
                            f"/events?since={cursor}",
                            token=token,
                            timeout=args.timeout,
                        )
                        if f_code == 200:
                            for entry in f_data.get("entries") or []:
                                print(format_trace_entry(entry, color), flush=True)
                        succeeded = bool(st_data.get("installSucceeded"))
                        summary = st_data.get("statusHeadline", "")
                        tag = colorize("DONE: SUCCEEDED", "INFO", color) if succeeded else colorize("DONE: FAILED", "ERROR", color)
                        print(f"\n{tag} — {summary}", flush=True)
                        return 0 if succeeded else 1

            time.sleep(interval)
    except KeyboardInterrupt:
        return 0


# MARK: - Command Dispatch

STRING_ONLY_KEYS = {"action", "confirm", "path", "mode", "directory"}
FLOAT_KEYS = {"value"}


def parse_arg_pairs(pairs: List[str]) -> Dict[str, Any]:
    parsed: Dict[str, Any] = {}
    for raw in pairs:
        if "=" not in raw:
            raise ValueError(f"Invalid --arg '{raw}': expected key=value format.")
        key, val = raw.split("=", 1)
        key = key.strip()
        if not key:
            raise ValueError(f"Invalid --arg '{raw}': empty key.")

        if key in STRING_ONLY_KEYS:
            parsed[key] = val
        elif key in FLOAT_KEYS:
            parsed[key] = float(val)
        elif val.lower() == "true":
            parsed[key] = True
        elif val.lower() == "false":
            parsed[key] = False
        else:
            try:
                parsed[key] = int(val)
            except ValueError:
                try:
                    parsed[key] = float(val)
                except ValueError:
                    parsed[key] = val
    return parsed


def cmd_send(args: argparse.Namespace) -> int:
    host, port, token = resolve_connection(args)
    payload: Dict[str, Any] = {"action": args.action}
    try:
        payload.update(parse_arg_pairs(args.arg or []))
    except ValueError as exc:
        print(f"Argument error: {exc}", file=sys.stderr)
        return 2

    status_code, data = http_json(host, port, "POST", "/cmd", token=token, body=payload, timeout=args.timeout)
    if args.json:
        print(json.dumps(data, indent=2, ensure_ascii=False))
        return 0 if (status_code == 200 and data.get("ok")) else 1

    color = use_color(args.no_color)
    ok = status_code == 200 and bool(data.get("ok"))
    if ok:
        print(colorize(f"OK [{args.action}]", "INFO", color))
        for key in ("statusHeadline", "message", "mode", "windowsSizeGiB", "el2FlagsHex", "exportedPath", "logPath", "started", "isInstalling"):
            if key in data and data[key] is not None:
                print(f"  {key}: {data[key]}")
        return 0

    err_msg = data.get("error", f"HTTP {status_code}")
    print(colorize(f"FAILED [{args.action}] (HTTP {status_code}): {err_msg}", "ERROR", color), file=sys.stderr)
    return 1


# MARK: - Pull Trace

def render_pulled_log(host: str, port: int, status_data: Dict[str, Any], plan_data: List[Dict[str, Any]], entries: List[Dict[str, Any]], remote_exported: Optional[str]) -> str:
    lines: List[str] = [
        "=== AsiWin Remote Trace Snapshot ===",
        f"Pulled At  : {dt.datetime.now(dt.timezone.utc).isoformat()}",
        f"Target     : {host}:{port}",
    ]
    if remote_exported:
        lines.append(f"Remote File: {remote_exported}")

    hw = status_data.get("hardware") or {}
    opts = status_data.get("options") or {}
    lines.append(f"Mode       : {opts.get('mode', '?')} | EL2 Flags: {status_data.get('el2FlagsHex', '?')}")
    if hw:
        soc = hw.get("socProfile") or {}
        lines.append(f"Host       : {hw.get('modelIdentifier')} ({soc.get('marketingName')}, {soc.get('socId')}) | Serial={hw.get('serialNumber')}")
    lines.append(f"Headline   : {status_data.get('statusHeadline', '')}")
    if status_data.get("lastErrorMessage"):
        lines.append(f"Last Error : {status_data['lastErrorMessage']}")

    checks = status_data.get("preflightChecks") or []
    if checks:
        lines.append("\n--- Preflight Checks ---")
        for c in checks:
            lines.append(f"[{c.get('severity')}] {c.get('title')}: {c.get('detail')}")

    if plan_data:
        lines.append("\n--- Planned Commands ---")
        for idx, p in enumerate(plan_data, start=1):
            tag = "DESTRUCTIVE" if p.get("destructive") else "READ-ONLY"
            lines.append(f"{idx}. [{p.get('stage')}][{tag}] {p.get('description')}")
            lines.append(f"    {p.get('renderedCommandLine')}")

    lines.append(f"\n--- Structured Trace ({len(entries)} entries) ---")
    for entry in entries:
        lines.append(format_trace_entry(entry, color=False))
    lines.append("")
    return "\n".join(lines)


def cmd_pull_trace(args: argparse.Namespace) -> int:
    host, port, token = resolve_connection(args)

    # 1. Ask target to export its local trace bundle too
    remote_exported: Optional[str] = None
    try:
        exp_code, exp_data = http_json(
            host,
            port,
            "POST",
            "/cmd",
            token=token,
            body={"action": "export_trace"},
            timeout=args.timeout,
        )
        if exp_code == 200 and exp_data.get("ok"):
            remote_exported = exp_data.get("exportedPath")
    except BridgeClientError:
        pass

    # 2. Fetch complete status, plan, and events over HTTP
    st_code, status_data = http_json(host, port, "GET", "/status", token=token, timeout=args.timeout)
    if st_code != 200:
        print(f"Error fetching /status ({st_code}): {status_data}", file=sys.stderr)
        return 1

    pl_code, plan_data = http_json(host, port, "GET", "/plan", token=token, timeout=args.timeout)
    if pl_code != 200 or not isinstance(plan_data, list):
        plan_data = []

    ev_code, events_data = http_json(host, port, "GET", "/events?since=0", token=token, timeout=args.timeout)
    if ev_code != 200:
        print(f"Error fetching /events ({ev_code}): {events_data}", file=sys.stderr)
        return 1

    entries = events_data.get("entries") or []
    out_dir = Path(args.out).expanduser().resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    json_path = out_dir / f"asiwin-remote-trace-{stamp}.json"
    log_path = out_dir / f"asiwin-remote-trace-{stamp}.log"

    bundle = {
        "pulledAt": dt.datetime.now(dt.timezone.utc).isoformat(),
        "target": {"host": host, "port": port},
        "remoteExportedPath": remote_exported,
        "status": status_data,
        "plan": plan_data,
        "entries": entries,
    }
    json_path.write_text(json.dumps(bundle, indent=2, ensure_ascii=False), encoding="utf-8")

    log_text = render_pulled_log(host, port, status_data, plan_data, entries, remote_exported)
    log_path.write_text(log_text, encoding="utf-8")

    if args.print_log:
        print(log_text)
    else:
        color = use_color(args.no_color)
        print(colorize("Pulled trace snapshot successfully.", "INFO", color))
        if remote_exported:
            print(f"  Remote exported : {remote_exported}")
        print(f"  Local JSON      : {json_path}")
        print(f"  Local LOG       : {log_path}")
        print(f"  Trace entries   : {len(entries)}")
        if entries:
            tail = entries[-10:]
            print(f"\nLast {len(tail)} trace entries:")
            for entry in tail:
                print("  " + format_trace_entry(entry, color))
    return 0


# MARK: - CLI Argument Parsing

def build_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--host", help="Target host/IP (e.g. 169.254.x.y or 127.0.0.1)")
    common.add_argument("--port", type=int, help=f"Target TCP port (default: {DEFAULT_PORT} or endpoint file)")
    common.add_argument("--token", help="X-AsiWin-Token authentication header (or ASIWIN_BRIDGE_TOKEN)")
    common.add_argument("--timeout", type=float, default=10.0, help="HTTP request timeout in seconds (default: 10.0)")
    common.add_argument("--no-color", action="store_true", help="Disable ANSI color output")

    parser = argparse.ArgumentParser(
        prog="asiwin_remote_ctl.py",
        description="Monitor and control AsiWin Installer.app over USB-C link-local bridge or loopback.",
    )
    sub = parser.add_subparsers(dest="subcommand", required=True)

    p_disc = sub.add_parser("discover", parents=[common], help="Discover AsiWin bridges via Bonjour, endpoint file, and USB-C ARP")
    p_disc.add_argument("--bonjour-timeout", type=float, default=2.0, help="Bounded dns-sd browse timeout in seconds (default: 2.0)")
    p_disc.add_argument("--json", action="store_true", help="Output raw JSON")
    p_disc.set_defaults(func=cmd_discover)

    p_status = sub.add_parser("status", parents=[common], help="Print installer status, hardware, preflight, and progress")
    p_status.add_argument("--json", action="store_true", help="Output raw JSON")
    p_status.set_defaults(func=cmd_status)

    p_plan = sub.add_parser("plan", parents=[common], help="Print every planned command across all 6 stages")
    p_plan.add_argument("--json", action="store_true", help="Output raw JSON")
    p_plan.set_defaults(func=cmd_plan)

    p_watch = sub.add_parser("watch", parents=[common], help="Stream live colorized trace events")
    p_watch.add_argument("--interval", type=float, default=0.25, help="Polling interval in seconds (default: 0.25)")
    p_watch.add_argument("--since", type=int, default=0, help="Starting trace entry index (default: 0)")
    p_watch.add_argument("--until-done", action="store_true", help="Exit automatically when installation finishes")
    p_watch.set_defaults(func=cmd_watch)

    p_cmd = sub.add_parser("cmd", parents=[common], help="Send a POST /cmd control action")
    p_cmd.add_argument(
        "action",
        help="Command action (refresh, auto_partition, set_size_gib, select_image, set_mode, set_flags, start, cancel, reset, export_trace)",
    )
    p_cmd.add_argument("--arg", action="append", default=[], metavar="KEY=VAL", help="Command JSON argument (repeatable)")
    p_cmd.add_argument("--json", action="store_true", help="Output raw JSON")
    p_cmd.set_defaults(func=cmd_send)

    p_pull = sub.add_parser("pull-trace", parents=[common], help="Export trace on target and save full JSON + LOG locally")
    p_pull.add_argument("--out", default="./asiwin-traces", help="Output directory on host Mac (default: ./asiwin-traces)")
    p_pull.add_argument("--print", dest="print_log", action="store_true", help="Print full log to stdout after saving")
    p_pull.set_defaults(func=cmd_pull_trace)

    return parser


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except BridgeClientError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

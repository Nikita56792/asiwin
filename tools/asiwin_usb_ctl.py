#!/usr/bin/env python3
"""
AsiWin USB-C Companion Setup CLI (`tools/asiwin_usb_ctl.py`)

Discovers and drives `AsiWin USB Setup.app` running on the target MacBook Air M2
over a direct USB-C / Thunderbolt Bridge cable (bridge0: 169.254.x.x / fe80:: / Bonjour _asiwin-usb._tcp)
or locally via 127.0.0.1:18422.

Usage:
  python3 tools/asiwin_usb_ctl.py discover
  python3 tools/asiwin_usb_ctl.py diag [--host <ip>] [--code <CODE>]
  python3 tools/asiwin_usb_ctl.py status [--host <ip>]
  python3 tools/asiwin_usb_ctl.py run "<shell command>" [--root] [--cwd <dir>] [--timeout <sec>] [--no-wait]
  python3 tools/asiwin_usb_ctl.py job <id> [--wait]
  python3 tools/asiwin_usb_ctl.py jobs
  python3 tools/asiwin_usb_ctl.py cancel [--id <id>]
  python3 tools/asiwin_usb_ctl.py download <remote_path> <local_path>
  python3 tools/asiwin_usb_ctl.py upload <local_file> (--path <remote_path> | --dest WINESP|ASIWIN_TMP|TMP_STAGE --relpath <path>)
  python3 tools/asiwin_usb_ctl.py op thin_snapshots --wait [--host <ip>]
  python3 tools/asiwin_usb_ctl.py op erase_slice --slice disk0s5 --wait [--host <ip>]
  python3 tools/asiwin_usb_ctl.py op expand_apfs --store disk0s2 --wait [--host <ip>]
  python3 tools/asiwin_usb_ctl.py op resize_apfs --store disk0s2 --target-bytes <N> --wait [--host <ip>]
  python3 tools/asiwin_usb_ctl.py op add_partition --after disk0s2 --fs ExFAT --label ASIWIN_TMP --size 4294967296B --wait
  python3 tools/asiwin_usb_ctl.py op deploy_qcow2 --src "/Volumes/Samsung SSD/AsiWin-M2-Installer/images/win11-arm64-l4-installed.qcow2" --wait
  python3 tools/asiwin_usb_ctl.py op stage_bundle --bundle "/Volumes/Samsung SSD/AsiWin-M2-Installer" --boot "/Volumes/Samsung SSD/AsiWin-M2-Installer/images/asiwin-t8112-boot.bin" --wait
  python3 tools/asiwin_usb_ctl.py op verify_install --disk disk0 --wait
  python3 tools/asiwin_usb_ctl.py op rollback_all --disk disk0 --store disk0s2 --wait
"""

from __future__ import annotations

import argparse
import hashlib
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

DEFAULT_PORT = 18422


def base_url(host: str, port: int) -> str:
    if ":" in host and not host.startswith("["):
        # URL-encode IPv6 scope % -> %25
        enc = host.replace("%", "%25")
        return f"http://[{enc}]:{port}"
    return f"http://{host}:{port}"


def http_req(
    host: str,
    port: int,
    method: str,
    path: str,
    token: Optional[str] = None,
    code: Optional[str] = None,
    json_body: Optional[Dict[str, Any]] = None,
    raw_body: Optional[bytes] = None,
    timeout: float = 15.0,
) -> Tuple[int, Any]:
    url = f"{base_url(host, port)}{path}"
    headers = {"Accept": "application/json"}
    if token:
        headers["X-AsiWin-Token"] = token
    if code:
        headers["X-AsiWin-Code"] = code
    data = raw_body
    if json_body is not None:
        data = json.dumps(json_body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            txt = resp.read().decode("utf-8", errors="replace")
            return resp.status, (json.loads(txt) if txt.strip() else {})
    except urllib.error.HTTPError as e:
        txt = e.read().decode("utf-8", errors="replace")
        try:
            return e.code, json.loads(txt)
        except Exception:
            return e.code, {"ok": False, "error": txt or str(e)}


def http_req_raw(
    host: str,
    port: int,
    method: str,
    path: str,
    token: Optional[str] = None,
    timeout: float = 60.0,
) -> Tuple[int, Dict[str, str], bytes]:
    url = f"{base_url(host, port)}{path}"
    headers: Dict[str, str] = {}
    if token:
        headers["X-AsiWin-Token"] = token
    req = urllib.request.Request(url, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            hdrs = {k.lower(): v for k, v in resp.headers.items()}
            return resp.status, hdrs, resp.read()
    except urllib.error.HTTPError as e:
        hdrs = {k.lower(): v for k, v in e.headers.items()} if e.headers else {}
        return e.code, hdrs, e.read()


def probe_health(host: str, port: int, pairing_code: Optional[str] = None, timeout: float = 1.0) -> Optional[Dict[str, Any]]:
    try:
        code, data = http_req(host, port, "GET", "/health", code=pairing_code, timeout=timeout)
        if code == 200 and isinstance(data, dict) and data.get("ok") and data.get("app") == "AsiWinUsbSetup":
            data["_host"] = host
            return data
    except Exception:
        pass
    return None


def discover_candidates(include_loopback: bool = True) -> List[str]:
    candidates: List[str] = []

    # 1. Ping broadcast / multicast on bridge0 to warm ARP & IPv6 NDP caches!
    subprocess.run(["/sbin/ping6", "-c", "1", "-t", "1", "ff02::1%bridge0"], capture_output=True)

    # 2. IPv4 ARP table on bridge0 (169.254.x.x)
    p_arp = subprocess.run(["/usr/sbin/arp", "-an", "-i", "bridge0"], capture_output=True, text=True)
    for m in re.finditer(r"\((169\.254\.\d+\.\d+)\)", p_arp.stdout):
        ip = m.group(1)
        if ip not in candidates:
            candidates.append(ip)

    # 3. IPv6 NDP neighbors on bridge0 (fe80::...%bridge0)
    p_ndp = subprocess.run(["/usr/sbin/ndp", "-an"], capture_output=True, text=True)
    for line in p_ndp.stdout.splitlines():
        if "bridge0" in line and line.startswith("fe80::"):
            addr = line.split()[0]
            # Skip our own link-local address
            if "permanent" in line.lower():
                continue
            if "%" not in addr:
                addr = f"{addr}%bridge0"
            if addr not in candidates:
                candidates.append(addr)

    # 4. Bonjour _asiwin-usb._tcp (quick 1.5s browse)
    try:
        proc = subprocess.Popen(["/usr/bin/dns-sd", "-B", "_asiwin-usb._tcp", "local."], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        time.sleep(1.2)
        proc.terminate()
        out, _ = proc.communicate(timeout=2)
        for line in out.splitlines():
            if "Add" in line and "_asiwin-usb._tcp" in line:
                inst = line.split("_asiwin-usb._tcp.", 1)[-1].strip()
                if inst:
                    # Resolve via dns-sd -L
                    pl = subprocess.Popen(["/usr/bin/dns-sd", "-L", inst, "_asiwin-usb._tcp", "local."], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
                    time.sleep(0.8)
                    pl.terminate()
                    lout, _ = pl.communicate(timeout=2)
                    m = re.search(r"can be reached at\s+([^\s:]+):(\d+)", lout)
                    if m:
                        h = m.group(1)
                        if h not in candidates:
                            candidates.append(h)
    except Exception:
        pass

    if include_loopback:
        candidates.append("127.0.0.1")

    return candidates


def resolve_target(host: Optional[str], port: int, pairing_code: Optional[str] = None) -> Tuple[str, int, str, Dict[str, Any]]:
    code = pairing_code or os.environ.get("ASIWIN_USB_CODE")
    if host:
        h = probe_health(host, port, pairing_code=code, timeout=2.0)
        if not h:
            raise SystemExit(f"[ERROR] Cannot reach AsiWin USB Setup at {host}:{port}")
        if not h.get("token"):
            raise SystemExit(f"[ERROR] Target {host}:{port} requires 6-char pairing code (--code <CODE> or ASIWIN_USB_CODE).")
        return host, port, h["token"], h

    for cand in discover_candidates(include_loopback=True):
        h = probe_health(cand, port, pairing_code=code, timeout=1.0)
        if h:
            if not h.get("token"):
                raise SystemExit(f"[ERROR] Target {cand}:{port} requires 6-char pairing code (--code <CODE> or ASIWIN_USB_CODE).")
            return cand, port, h["token"], h
    raise SystemExit("[ERROR] No running AsiWin USB Setup.app found on USB-C bridge0 or 127.0.0.1.")


def cmd_discover(args: argparse.Namespace) -> int:
    code = args.code or os.environ.get("ASIWIN_USB_CODE")
    hits = []
    for cand in discover_candidates(include_loopback=True):
        h = probe_health(cand, args.port, pairing_code=code, timeout=1.0)
        if h:
            hits.append(h)
    if not hits:
        print("No AsiWin USB Setup.app instances found on USB-C (bridge0) or loopback.")
        return 1
    for h in hits:
        print(
            f"[FOUND] {h['_host']}:{h['port']} | {h['model']} (SoC={h['socId']}, S/N={h['serial']}) "
            f"| admin={h['adminAuthorized']} | exec={h.get('execEnabled')} | busy={h['busy']} "
            f"| bridgeIPv4={h.get('bridgeIPv4')} | lanIPv4={h.get('lanIPv4')} | requiresCode={h.get('requiresCode')}"
        )
    return 0


def cmd_diag(args: argparse.Namespace) -> int:
    host, port, token, health = resolve_target(args.host, args.port, args.code)
    code, diag = http_req(host, port, "GET", "/diag", token=token, timeout=20.0)
    if code != 200:
        print(f"[ERROR] /diag failed ({code}): {diag}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(diag, indent=2, ensure_ascii=False))
        return 0

    hw = diag["hardware"]
    print(f"=== AsiWin USB-C Diagnostics ({host}:{port}) ===")
    print(f"Model      : {hw['modelIdentifier']} ({hw['socProfile']['marketingName']} / {hw['socProfile']['socId']})")
    print(f"Serial     : {hw['serialNumber']} | macOS {hw['macOSVersion']} ({hw['macOSBuild']}) | RAM {hw['ramBytes']/1024**3:.0f} GiB")
    print(f"Admin Auth : {health['adminAuthorized']} | QCOW2 Helper: {diag.get('bundledQcow2Helper')}")
    print("\n--- Eligible APFS Containers ---")
    for c in hw.get("eligibleContainers", []):
        min_s = c.get("apfsMinShrinkBytes")
        min_str = f"{min_s/1024**3:.1f} GiB" if min_s else "n/a"
        res = c.get("residue")
        res_str = f"YES (+{res['unallocatedFreeBytes']/1024**3:.1f} GiB unalloc, {len(res['slices'])} slices)" if res else "none"
        print(f"  {c['volumeName']} ({c['apfsPhysicalStore']}): total={c['totalBytes']/1024**3:.1f} GiB, free={c['freeBytes']/1024**3:.1f} GiB, apfsMinShrink={min_str}, residue={res_str}")
    print("\n--- diskutil list ---\n" + diag.get("diskutilList", "").strip())
    for store, lim in diag.get("apfsLimitsByStore", {}).items():
        print(f"\n--- APFS resizeContainer {store} limits ---\n" + lim.strip())
    print("\n--- Time Machine Local Snapshots ---\n" + (diag.get("tmSnapshots", "").strip() or "(none)"))
    print("\n--- df -h ---\n" + diag.get("dfOutput", "").strip())
    print("\n--- /Volumes ---\n" + diag.get("volumesList", "").strip())
    if diag.get("lastLiveInstallLog"):
        print("\n--- last-live-install.log ---\n" + diag["lastLiveInstallLog"].strip())
    return 0


def cmd_status(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    code, st = http_req(host, port, "GET", "/status", token=token)
    print(json.dumps(st, indent=2, ensure_ascii=False))
    return 0 if code == 200 else 1


def stream_job_until_done(host: str, port: int, token: str, job_id: int) -> int:
    offset = 0
    consecutive_timeouts = 0
    try:
        while True:
            try:
                code, snap = http_req(host, port, "GET", f"/job?id={job_id}&offset={offset}", token=token, timeout=30.0)
                consecutive_timeouts = 0
            except Exception as e:
                consecutive_timeouts += 1
                if consecutive_timeouts > 10:
                    print(f"[ERROR] Lost connection polling job #{job_id}: {e}", file=sys.stderr)
                    return 1
                time.sleep(1.0)
                continue
            if code != 200 or not snap.get("ok"):
                print(f"[ERROR] Failed polling job #{job_id} ({code}): {snap}", file=sys.stderr)
                return 1
            out = snap.get("output", "")
            if out:
                sys.stdout.write(out)
                sys.stdout.flush()
            offset = int(snap.get("nextOffset", offset))
            if not snap.get("running"):
                rc = snap.get("exitCode")
                return int(rc) if rc is not None else 0
            time.sleep(0.15)
    except KeyboardInterrupt:
        print(f"\n[CANCEL] Sending cancel for remote job #{job_id}...", file=sys.stderr, flush=True)
        http_req(host, port, "POST", f"/cancel?id={job_id}", token=token)
        return 130


def cmd_run(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    payload: Dict[str, Any] = {
        "command": args.command,
        "asRoot": bool(args.root),
    }
    if args.cwd:
        payload["cwd"] = args.cwd
    if args.timeout is not None:
        payload["timeoutSeconds"] = args.timeout

    code, resp = http_req(host, port, "POST", "/exec", token=token, json_body=payload)
    if code != 200 or not resp.get("ok"):
        print(f"[ERROR] Remote exec rejected ({code}): {resp}", file=sys.stderr)
        return 1
    job_id = int(resp["jobId"])
    if args.no_wait:
        print(json.dumps(resp, indent=2, ensure_ascii=False))
        return 0
    return stream_job_until_done(host, port, token, job_id)


def cmd_job(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    if args.wait:
        return stream_job_until_done(host, port, token, args.job_id)
    code, snap = http_req(host, port, "GET", f"/job?id={args.job_id}&offset={args.offset}", token=token)
    print(json.dumps(snap, indent=2, ensure_ascii=False))
    return 0 if code == 200 else 1


def cmd_jobs(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    code, data = http_req(host, port, "GET", "/jobs", token=token)
    if code != 200:
        print(json.dumps(data, indent=2, ensure_ascii=False), file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(data, indent=2, ensure_ascii=False))
        return 0
    for j in data.get("jobs", []):
        st = "RUNNING" if j["running"] else f"rc={j['exitCode']}"
        mode = "root" if j["asRoot"] else "user"
        print(f"#{j['id']:>3} [{mode:4}] {st:8} ({j['outputBytes']} B) $ {j['command'][:100]}")
    return 0


def cmd_cancel(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    q = f"?id={args.id}" if args.id is not None else ""
    code, resp = http_req(host, port, "POST", f"/cancel{q}", token=token)
    print(json.dumps(resp, indent=2, ensure_ascii=False))
    return 0 if code == 200 else 1


def cmd_op(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    _, st0 = http_req(host, port, "GET", "/status", token=token)
    log_idx = int(st0.get("logCount", 0))

    payload: Dict[str, Any] = {"op": args.op_name}
    if args.store: payload["store"] = args.store
    if args.slice: payload["slice"] = args.slice
    if args.disk: payload["physicalDisk"] = args.disk
    if args.target_bytes is not None: payload["targetBytes"] = args.target_bytes
    if args.after: payload["afterTarget"] = args.after
    if args.fs: payload["fs"] = args.fs
    if args.label: payload["label"] = args.label
    if args.size: payload["sizeArg"] = args.size
    if args.src: payload["srcPath"] = args.src
    if args.bundle: payload["bundleRoot"] = args.bundle
    if args.boot: payload["bootBinPath"] = args.boot
    if args.thin_bytes is not None: payload["thinBytes"] = args.thin_bytes

    code, resp = http_req(host, port, "POST", "/op", token=token, json_body=payload)
    if code != 200 or not resp.get("ok"):
        print(f"[ERROR] Op '{args.op_name}' rejected ({code}): {resp}", file=sys.stderr)
        return 1
    print(f"[OK] Dispatched '{args.op_name}' on {host}:{port}")

    if not args.wait:
        return 0

    while True:
        time.sleep(0.35)
        _, logs = http_req(host, port, "GET", f"/logs?since={log_idx}", token=token)
        for line in logs.get("lines", []):
            print(f"  [{line['level']}] {line['text']}", flush=True)
        log_idx = int(logs.get("nextIndex", log_idx))
        _, st = http_req(host, port, "GET", "/status", token=token)
        if not st.get("busy"):
            rc = st.get("lastExitCode")
            print(f"[DONE] '{args.op_name}' finished with exitCode={rc}")
            return 0 if rc == 0 else 1


def cmd_download(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    qs = urllib.parse.urlencode({"path": args.remote_path}, quote_via=urllib.parse.quote)
    code, hdrs, data = http_req_raw(host, port, "GET", f"/download?{qs}", token=token, timeout=120.0)
    if code != 200:
        print(f"[ERROR] Download failed ({code}): {data.decode('utf-8', errors='replace')}", file=sys.stderr)
        return 1
    dst = Path(args.local_path)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(data)
    local_sha = hashlib.sha256(data).hexdigest()
    remote_sha = hdrs.get("x-asiwin-sha256", "")
    if remote_sha and local_sha != remote_sha:
        print(f"[ERROR] SHA-256 mismatch: local={local_sha} remote={remote_sha}", file=sys.stderr)
        return 1
    print(json.dumps({"ok": True, "path": str(dst), "bytes": len(data), "sha256": local_sha}, indent=2))
    return 0


def cmd_upload(args: argparse.Namespace) -> int:
    host, port, token, _ = resolve_target(args.host, args.port, args.code)
    src = Path(args.local_file)
    data = src.read_bytes()
    if args.path:
        qs = urllib.parse.urlencode({"path": args.path}, quote_via=urllib.parse.quote)
    elif args.dest and args.relpath:
        qs = urllib.parse.urlencode({"dest": args.dest, "relpath": args.relpath}, quote_via=urllib.parse.quote)
    else:
        print("[ERROR] Specify either --path <remote_abs_path> OR --dest + --relpath", file=sys.stderr)
        return 2
    code, resp = http_req(host, port, "POST", f"/upload?{qs}", token=token, raw_body=data, timeout=120.0)
    print(json.dumps(resp, indent=2, ensure_ascii=False))
    if code != 200 or not resp.get("ok"):
        return 1
    local_sha = hashlib.sha256(data).hexdigest()
    if resp.get("sha256") and resp["sha256"] != local_sha:
        print(f"[ERROR] Upload SHA-256 mismatch: local={local_sha} remote={resp['sha256']}", file=sys.stderr)
        return 1
    return 0


def main() -> int:
    p = argparse.ArgumentParser(description="AsiWin USB-C Companion Setup CLI")
    p.add_argument("--host", default=None, help="Target USB-C IPv4/IPv6 host (auto-discovers bridge0 if omitted)")
    p.add_argument("--port", type=int, default=DEFAULT_PORT)
    p.add_argument("--code", default=None, help="6-char pairing code (needed only for optional Wi-Fi/LAN mode)")
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("discover")

    p_diag = sub.add_parser("diag")
    p_diag.add_argument("--json", action="store_true")

    sub.add_parser("status")

    p_run = sub.add_parser("run", help="Run any shell command on target Mac and stream live output")
    p_run.add_argument("command")
    p_run.add_argument("--root", action="store_true", help="Run inside Touch-ID-authorized root worker")
    p_run.add_argument("--cwd", default=None, help="Remote working directory")
    p_run.add_argument("--timeout", type=int, default=None, help="Timeout in seconds (0 = unlimited)")
    p_run.add_argument("--no-wait", action="store_true", help="Start in background and print jobId")

    p_job = sub.add_parser("job", help="Inspect or tail a remote job")
    p_job.add_argument("job_id", type=int)
    p_job.add_argument("--offset", type=int, default=0)
    p_job.add_argument("--wait", action="store_true")

    p_jobs = sub.add_parser("jobs", help="List remote exec jobs")
    p_jobs.add_argument("--json", action="store_true")

    p_cancel = sub.add_parser("cancel", help="Cancel running remote job or root operation")
    p_cancel.add_argument("--id", type=int, default=None)

    p_dl = sub.add_parser("download", help="Download a file from target Mac")
    p_dl.add_argument("remote_path")
    p_dl.add_argument("local_path")

    p_op = sub.add_parser("op")
    p_op.add_argument("op_name")
    p_op.add_argument("--store")
    p_op.add_argument("--slice")
    p_op.add_argument("--disk")
    p_op.add_argument("--target-bytes", type=int)
    p_op.add_argument("--after")
    p_op.add_argument("--fs")
    p_op.add_argument("--label")
    p_op.add_argument("--size")
    p_op.add_argument("--src")
    p_op.add_argument("--bundle")
    p_op.add_argument("--boot")
    p_op.add_argument("--thin-bytes", type=int)
    p_op.add_argument("--wait", action="store_true")

    p_up = sub.add_parser("upload")
    p_up.add_argument("local_file")
    p_up.add_argument("--path", default=None, help="Absolute destination path on target Mac")
    p_up.add_argument("--dest", default=None, choices=["WINESP", "ASIWIN_TMP", "TMP_STAGE"])
    p_up.add_argument("--relpath", default=None)

    args = p.parse_args()
    if args.cmd == "discover": return cmd_discover(args)
    if args.cmd == "diag": return cmd_diag(args)
    if args.cmd == "status": return cmd_status(args)
    if args.cmd == "run": return cmd_run(args)
    if args.cmd == "job": return cmd_job(args)
    if args.cmd == "jobs": return cmd_jobs(args)
    if args.cmd == "cancel": return cmd_cancel(args)
    if args.cmd == "download": return cmd_download(args)
    if args.cmd == "op": return cmd_op(args)
    if args.cmd == "upload": return cmd_upload(args)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
